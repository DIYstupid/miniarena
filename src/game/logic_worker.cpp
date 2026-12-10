#include "logic_worker.h"
#include "room.h"
#include "messages.pb.h"

#include <spdlog/spdlog.h>
#include <chrono>
#include <fstream>
#include <filesystem>
#include <cstdlib>

namespace miniarena {

LogicWorker::LogicWorker(int id)
    : id_(id) {}

LogicWorker::~LogicWorker() {
    stop();
}

void LogicWorker::start() {
    if (thread_.joinable()) throw std::logic_error("LogicWorker already started");
    running_ = true;
    try { thread_ = std::thread(&LogicWorker::run, this); }
    catch (...) { running_ = false; throw; }
}

void LogicWorker::run() {
    spdlog::info("LogicWorker {}: starting", id_);

    std::ofstream metrics;
    if (const char* directory = std::getenv("MINIARENA_METRICS_DIR")) {
        metrics.open(std::filesystem::path(directory) / ("worker-" + std::to_string(id_) + ".csv"));
        if (metrics) metrics << "unix_us,wall_us,interval_us,compute_us,lateness_us,rooms,humans,npcs,commands,queued,broadcasts,payload_bytes\n";
        else spdlog::error("Cannot open worker metrics in {}", directory);
    }
    const auto origin = std::chrono::steady_clock::now();
    auto last_tick = origin;

    while (running_) {
        drainPendingOps();

        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - last_tick).count();

        if (elapsed >= TickEngine::kTickIntervalMs) {
            auto t0 = std::chrono::steady_clock::now();
            tick();
            auto t1 = std::chrono::steady_clock::now();
            const auto interval = std::chrono::duration_cast<std::chrono::microseconds>(now - last_tick).count();
            last_tick = now;
            int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
            if (metrics) {
                metrics << std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count() << ','
                        << std::chrono::duration_cast<std::chrono::microseconds>(now - origin).count() << ','
                        << interval << ',' << us << ',' << std::max<int64_t>(0, interval - 50000) << ','
                        << metric_rooms_ << ',' << metric_humans_ << ',' << metric_npcs_ << ','
                        << metric_commands_ << ',' << cmd_queue_.size() << ',' << metric_broadcasts_ << ',' << metric_bytes_ << '\n';
                if (tick_count_ % 200 == 0) metrics.flush();
            }
            tick_durations_.push_back(us);
            if (++tick_count_ % 200 == 0) {
                auto cp = tick_durations_;
                std::sort(cp.begin(), cp.end());
                size_t n = cp.size();
                char buf[128];
                snprintf(buf, sizeof(buf), "Tick[%ld] P50=%ldus P95=%ldus P99=%ldus Max=%ldus\n",
                         tick_count_, cp[n*50/100], cp[n*95/100], cp[n*99/100], cp.back());
                write(2, buf, strlen(buf));
                tick_durations_.clear();
            }
        }

        auto remaining = TickEngine::kTickIntervalMs - elapsed;
        if (remaining > 0) {
            std::unique_lock<std::mutex> lock(pending_mtx_);
            pending_cv_.wait_for(lock, std::chrono::milliseconds(remaining),
                                 [this] { return !running_ || !pending_ops_.empty(); });
        }
    }

    spdlog::info("LogicWorker {}: stopped", id_);
}

void LogicWorker::stop() {
    running_ = false;
    pending_cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}

void LogicWorker::addRoom(Room* room,
                           std::unordered_map<PlayerId, BattlePlayer> init_players,
                           std::string match_id, uint64_t max_ticks) {
    if (room->mode() == ModeId::TeamPvp && init_players.size() != 4)
        throw std::invalid_argument("Team PvP requires four players");
    if (room->mode() == ModeId::CoopPve && (init_players.size() < 2 || init_players.size() > 4))
        throw std::invalid_argument("PvE requires 2-4 players");
    for (const auto& [id, p] : init_players)
        if (!id || id >= kFirstNpcId || id != p.id || p.kind != EntityKind::Player)
            throw std::invalid_argument("Invalid initial player entity");
    auto data = std::make_shared<std::unordered_map<PlayerId, BattlePlayer>>(
        std::move(init_players));
    {
        std::lock_guard<std::mutex> lock(pending_mtx_);
        pending_ops_.push({RoomOp::AddRoom, room->id(), 0, data, 1, {}, std::move(match_id), max_ticks, room->mode()});
    }
    pending_cv_.notify_one();
}

void LogicWorker::finishRoom(RoomId room_id) {
    {
        std::lock_guard lock(pending_mtx_);
        pending_ops_.push({RoomOp::FinishRoom, room_id});
    }
    pending_cv_.notify_one();
}

BattleResult LogicWorker::freeze(RoomId id, RoomState& rs) {
    rs.finished = true;
    BattleResult result{rs.match_id, id, rs.tick, {}};
    for (const auto& [pid, p] : rs.players)
        if (p.kind == EntityKind::Player) result.players.push_back({pid, p.kills, p.deaths, p.damage_dealt, p.damage_taken, 0});
    std::sort(result.players.begin(), result.players.end(), [](const auto& a, const auto& b) {
        if (a.kills != b.kills) return a.kills > b.kills;
        if (a.damage_dealt != b.damage_dealt) return a.damage_dealt > b.damage_dealt;
        if (a.deaths != b.deaths) return a.deaths < b.deaths;
        return a.player_id < b.player_id;
    });
    // Equal combat scores share rank. ID only makes serialization/order stable.
    int rank = 0;
    for (size_t i = 0; i < result.players.size(); ++i) {
        auto& p = result.players[i];
        if (!i || p.kills != result.players[i-1].kills ||
            p.damage_dealt != result.players[i-1].damage_dealt || p.deaths != result.players[i-1].deaths)
            rank = static_cast<int>(i + 1);
        p.rank = rank;
    }
    if (rs.mode) rs.mode->decorate(result, rs.players);
    return result;
}

void LogicWorker::removeRoom(RoomId room_id) {
    {
        std::lock_guard<std::mutex> lock(pending_mtx_);
        pending_ops_.push({RoomOp::RemoveRoom, room_id, 0, nullptr});
    }
    pending_cv_.notify_one();
}

void LogicWorker::markDisconnected(PlayerId player_id, RoomId room_id, uint64_t epoch) {
    {
        std::lock_guard<std::mutex> lock(pending_mtx_);
        pending_ops_.push({RoomOp::MarkDisconnected, room_id, player_id, nullptr, epoch});
    }
    pending_cv_.notify_one();
}

void LogicWorker::reconnect(PlayerId player, RoomId room, uint64_t epoch,
                            std::function<void(bool, std::string)> completion) {
    {
        std::lock_guard lock(pending_mtx_);
        pending_ops_.push({RoomOp::Reconnect, room, player, nullptr, epoch, std::move(completion)});
    }
    pending_cv_.notify_one();
}

void LogicWorker::drainPendingOps() {
    std::unique_lock<std::mutex> lock(pending_mtx_);
    while (!pending_ops_.empty()) {
        auto op = std::move(pending_ops_.front());
        pending_ops_.pop();
        lock.unlock();

        std::unique_lock<std::shared_mutex> wlock(rooms_mtx_);
        switch (op.type) {
        case RoomOp::AddRoom: {
            auto players = std::static_pointer_cast<
                std::unordered_map<PlayerId, BattlePlayer>>(op.data);
            RoomState rs;
            rs.players = std::move(*players);
            rs.match_id = std::move(op.match_id);
            rs.max_ticks = op.max_ticks;
            rs.mode_id = op.mode;
            rs.mode = makeGameMode(op.mode);
            if (rs.mode) rs.mode->initialize(rs.players);
            rooms_[op.room_id] = std::move(rs);
            spdlog::info("LogicWorker {}: room {} added ({} players)",
                         id_, op.room_id, rooms_[op.room_id].players.size());
            break;
        }
        case RoomOp::FinishRoom: {
            auto it = rooms_.find(op.room_id);
            if (it != rooms_.end() && !it->second.finished) {
                auto result = freeze(op.room_id, it->second);
                wlock.unlock();
                if (finish_cb_) finish_cb_(std::move(result));
            }
            break;
        }
        case RoomOp::RemoveRoom:
            rooms_.erase(op.room_id);
            break;
        case RoomOp::MarkDisconnected:
            if (auto it = rooms_.find(op.room_id); it != rooms_.end()) {
                auto player = it->second.players.find(op.player_id);
                if (player == it->second.players.end() || player->second.kind != EntityKind::Player || player->second.connection_epoch != op.epoch ||
                    it->second.disconnected.contains(op.player_id)) break;
                {
                    player->second.moving = false;
                    player->second.dir_x = player->second.dir_y = 0;
                }
                it->second.disconnected[op.player_id] =
                    std::chrono::steady_clock::now();
            }
            break;
        case RoomOp::Reconnect: {
            bool restored = false;
            auto room = rooms_.find(op.room_id);
            if (room != rooms_.end()) {
                auto& rs = room->second;
                auto p = rs.players.find(op.player_id);
                auto disconnected = rs.disconnected.find(op.player_id);
                if (!rs.finished && p != rs.players.end() && p->second.kind == EntityKind::Player && op.epoch > p->second.connection_epoch &&
                    disconnected != rs.disconnected.end() &&
                    std::chrono::steady_clock::now() - disconnected->second < std::chrono::seconds(30)) {
                    p->second.connection_epoch = op.epoch;
                    p->second.moving = false;
                    p->second.dir_x = p->second.dir_y = 0;
                    rs.engine.resetSequence(op.player_id);
                    rs.disconnected.erase(disconnected);
                    restored = true;
                }
            }
            wlock.unlock();
            // Completion is enqueued before any subsequent Tick delivery.
            auto snapshot = restored ? getSnapshot(op.room_id) : std::string{};
            if (op.completion) op.completion(restored, std::move(snapshot));
            break;
        }
        }

        lock.lock();
    }
}

void LogicWorker::pushCommand(Command cmd) {
    cmd_queue_.push(std::move(cmd));
}

void LogicWorker::setSendCallback(SendCallback cb) {
    send_cb_ = std::move(cb);
}

void LogicWorker::tick() {
    metric_rooms_=metric_humans_=metric_npcs_=metric_commands_=metric_broadcasts_=metric_bytes_=0;
    // Route once, rather than scanning every worker command in every room.
    std::unordered_map<RoomId, std::vector<Command>> by_room;
    for (auto& cmd : cmd_queue_.drain()) { ++metric_commands_; by_room[cmd.room_id].push_back(std::move(cmd)); }
    struct Outbound { PlayerId recipient; RoomId room; uint64_t epoch; uint32_t message; std::string payload; };
    std::vector<Outbound> outbound;
    std::vector<BattleResult> finished;
    {
        std::unique_lock<std::shared_mutex> lock(rooms_mtx_);
        for (auto& [room_id, rs] : rooms_) {
            if (rs.finished) continue;
            ++metric_rooms_;
            for (const auto& [id,e] : rs.players) {
                if (e.kind == EntityKind::Player) ++metric_humans_;
                else if (e.alive) ++metric_npcs_;
            }
            auto now = std::chrono::steady_clock::now();
            for (auto it = rs.disconnected.begin(); it != rs.disconnected.end(); ++it) {
                if (now - it->second > std::chrono::seconds(30)) {
                    if (auto p = rs.players.find(it->first); p != rs.players.end() && p->second.alive) {
                        ++p->second.deaths;
                        p->second.moving = false;
                        p->second.alive = false;
                        p->second.hp = 0;
                    }
                }
            }
            auto& cmds = by_room[room_id];
            std::erase_if(cmds, [&](const Command& cmd) {
                auto p = rs.players.find(cmd.player_id);
                return p == rs.players.end() || p->second.kind != EntityKind::Player || rs.disconnected.contains(cmd.player_id) ||
                       p->second.connection_epoch != cmd.connection_epoch;
            });
            // Expand legacy broadcaster room sentinel here, while the owning
            // room is known. No recipient 0 escapes to the session layer.
            Broadcaster room_bc;
            room_bc.setSendCallback([&](PlayerId recipient, uint32_t message, const std::string& data) {
                if (recipient == 0) {
                    for (const auto& [pid, player] : rs.players)
                        if (player.kind == EntityKind::Player && !rs.disconnected.contains(pid)) outbound.push_back({pid, room_id, player.connection_epoch, message, data});
                } else if (rs.players.contains(recipient) && rs.players.at(recipient).kind == EntityKind::Player && !rs.disconnected.contains(recipient)) {
                    outbound.push_back({recipient, room_id, rs.players.at(recipient).connection_epoch, message, data});
                }
            });
            if (rs.mode) {
                std::unordered_set<PlayerId> disconnected;
                for (const auto& [pid, since] : rs.disconnected) disconnected.insert(pid);
                rs.mode->beforeTick(rs.players, disconnected);
                auto ai = rs.mode->serverCommands(rs.players);
                cmds.insert(cmds.end(), ai.begin(), ai.end());
            }
            rs.engine.processTick(rs.players, std::move(cmds), &room_bc, &rs.aoi);
            ++rs.tick;
            const bool mode_finished = rs.mode ? rs.mode->afterTick(rs.players, rs.tick, rs.max_ticks) :
                                                rs.max_ticks > 0 && rs.tick >= rs.max_ticks;
            for (const auto& [id, e] : rs.players) rs.aoi.update(id, e.pos_x, e.pos_y);
            const auto mode_state = rs.mode ? rs.mode->state() : ModeState{};
            for (const auto& [recipient, player] : rs.players) {
                if (player.kind != EntityKind::Player || rs.disconnected.contains(recipient)) continue;
                miniarena::BattleStateNotify state;
                state.set_room_id(room_id);
                state.set_tick(rs.tick);
                state.set_mode(static_cast<int>(rs.mode_id));
                state.set_wave(mode_state.wave); state.set_total_waves(mode_state.total_waves);
                state.set_remaining_enemies(mode_state.remaining_enemies); state.set_boss_alive(mode_state.boss_alive);
                state.set_team1_score(mode_state.team1_score); state.set_team2_score(mode_state.team2_score);
                state.set_remaining_ticks(rs.tick < rs.max_ticks ? rs.max_ticks - rs.tick : 0);
                for (auto pid : rs.aoi.getNearby(recipient)) {
                    const auto& bp = rs.players.at(pid);
                    auto* ps = state.add_players();
                    ps->set_player_id(bp.kind == EntityKind::Player ? bp.id : 0);
                    ps->set_entity_id(bp.id); ps->set_entity_kind(static_cast<int>(bp.kind));
                    ps->set_input_sequence(rs.engine.lastSequence(bp.id));
                    ps->set_position_x(bp.pos_x);
                    ps->set_position_y(bp.pos_y);
                    ps->set_direction_x(bp.dir_x);
                    ps->set_direction_y(bp.dir_y);
                    ps->set_hp(bp.hp);
                    ps->set_max_hp(bp.max_hp);
                    ps->set_alive(bp.alive);
                    ps->set_team_id(bp.team_id); ps->set_respawn_ticks(bp.respawn_ticks);
                }
                outbound.push_back({recipient, room_id, player.connection_epoch, 4004, state.SerializeAsString()});
            }
            if (mode_finished)
                finished.push_back(freeze(room_id, rs));
        }
    }
    // Snapshot readers and callbacks may now safely acquire rooms_mtx_.
    metric_broadcasts_ = outbound.size();
    for (const auto& msg : outbound) metric_bytes_ += msg.payload.size();
    if (send_cb_) for (const auto& msg : outbound)
        send_cb_(msg.recipient, msg.room, msg.epoch, msg.message, msg.payload);
    if (finish_cb_) for (auto& result : finished) finish_cb_(std::move(result));
}

std::string LogicWorker::getSnapshot(RoomId room_id) const {
    std::shared_lock<std::shared_mutex> lock(rooms_mtx_);

    miniarena::BattleSnapshotNotify snap;
    snap.set_room_id(room_id);

    auto it = rooms_.find(room_id);
    if (it == rooms_.end()) return {};
    snap.set_current_tick(it->second.tick);
    const auto& rs = it->second;
    const auto mode_state = rs.mode ? rs.mode->state() : ModeState{};
    snap.set_mode(static_cast<int>(rs.mode_id));
    snap.set_wave(mode_state.wave); snap.set_total_waves(mode_state.total_waves);
    snap.set_remaining_enemies(mode_state.remaining_enemies); snap.set_boss_alive(mode_state.boss_alive);
    snap.set_team1_score(mode_state.team1_score); snap.set_team2_score(mode_state.team2_score);
    snap.set_remaining_ticks(rs.tick < rs.max_ticks ? rs.max_ticks - rs.tick : 0);

    for (auto& [pid, bp] : it->second.players) {
        auto* ps = snap.add_players();
        ps->set_player_id(bp.kind == EntityKind::Player ? bp.id : 0);
        ps->set_entity_id(bp.id); ps->set_entity_kind(static_cast<int>(bp.kind));
        ps->set_input_sequence(rs.engine.lastSequence(bp.id));
        ps->set_position_x(bp.pos_x);
        ps->set_position_y(bp.pos_y);
        ps->set_direction_x(bp.dir_x);
        ps->set_direction_y(bp.dir_y);
        ps->set_hp(bp.hp);
        ps->set_max_hp(bp.max_hp);
        ps->set_alive(bp.alive);
        ps->set_team_id(bp.team_id); ps->set_respawn_ticks(bp.respawn_ticks);
    }

    std::string data;
    snap.SerializeToString(&data);
    return data;
}

}  // namespace miniarena
