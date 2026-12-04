#include "logic_worker.h"
#include "room.h"
#include "messages.pb.h"

#include <spdlog/spdlog.h>
#include <chrono>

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

    auto last_tick = std::chrono::steady_clock::now();

    while (running_) {
        drainPendingOps();

        auto now = std::chrono::steady_clock::now();
        auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
            now - last_tick).count();

        if (elapsed >= TickEngine::kTickIntervalMs) {
            auto t0 = std::chrono::steady_clock::now();
            tick();
            auto t1 = std::chrono::steady_clock::now();
            last_tick = now;
            int64_t us = std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count();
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
                           std::unordered_map<PlayerId, BattlePlayer> init_players) {
    auto data = std::make_shared<std::unordered_map<PlayerId, BattlePlayer>>(
        std::move(init_players));
    {
        std::lock_guard<std::mutex> lock(pending_mtx_);
        pending_ops_.push({RoomOp::AddRoom, room->id(), 0, data});
    }
    pending_cv_.notify_one();
}

void LogicWorker::removeRoom(RoomId room_id) {
    {
        std::lock_guard<std::mutex> lock(pending_mtx_);
        pending_ops_.push({RoomOp::RemoveRoom, room_id, 0, nullptr});
    }
    pending_cv_.notify_one();
}

void LogicWorker::markDisconnected(PlayerId player_id, RoomId room_id) {
    {
        std::lock_guard<std::mutex> lock(pending_mtx_);
        pending_ops_.push({RoomOp::MarkDisconnected, room_id, player_id, nullptr});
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
            rooms_[op.room_id] = std::move(rs);
            spdlog::info("LogicWorker {}: room {} added ({} players)",
                         id_, op.room_id, rooms_[op.room_id].players.size());
            break;
        }
        case RoomOp::RemoveRoom:
            rooms_.erase(op.room_id);
            break;
        case RoomOp::MarkDisconnected:
            if (auto it = rooms_.find(op.room_id); it != rooms_.end()) {
                if (auto player = it->second.players.find(op.player_id); player != it->second.players.end()) {
                    player->second.moving = false;
                    player->second.dir_x = player->second.dir_y = 0;
                }
                it->second.disconnected[op.player_id] =
                    std::chrono::steady_clock::now();
            }
            break;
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
    // Route once, rather than scanning every worker command in every room.
    std::unordered_map<RoomId, std::vector<Command>> by_room;
    for (auto& cmd : cmd_queue_.drain()) by_room[cmd.room_id].push_back(std::move(cmd));
    struct Outbound { PlayerId recipient; uint32_t message; std::string payload; };
    std::vector<Outbound> outbound;
    {
        std::unique_lock<std::shared_mutex> lock(rooms_mtx_);
        for (auto& [room_id, rs] : rooms_) {
            auto now = std::chrono::steady_clock::now();
            for (auto it = rs.disconnected.begin(); it != rs.disconnected.end(); ++it) {
                if (now - it->second > std::chrono::seconds(30)) {
                    if (auto p = rs.players.find(it->first); p != rs.players.end()) {
                        p->second.alive = false;
                        p->second.hp = 0;
                    }
                }
            }
            auto& cmds = by_room[room_id];
            std::erase_if(cmds, [&](const Command& cmd) {
                return rs.disconnected.contains(cmd.player_id);
            });
            // Expand legacy broadcaster room sentinel here, while the owning
            // room is known. No recipient 0 escapes to the session layer.
            Broadcaster room_bc;
            room_bc.setSendCallback([&](PlayerId recipient, uint32_t message, const std::string& data) {
                if (recipient == 0) {
                    for (const auto& [pid, player] : rs.players)
                        if (!rs.disconnected.contains(pid)) outbound.push_back({pid, message, data});
                } else if (rs.players.contains(recipient) && !rs.disconnected.contains(recipient)) {
                    outbound.push_back({recipient, message, data});
                }
            });
            rs.engine.processTick(rs.players, std::move(cmds), &room_bc, &rs.aoi);
            ++rs.tick;
            for (const auto& [recipient, player] : rs.players) {
                if (rs.disconnected.contains(recipient)) continue;
                miniarena::BattleStateNotify state;
                state.set_room_id(room_id);
                state.set_tick(rs.tick);
                for (auto pid : rs.aoi.getNearby(recipient)) {
                    const auto& bp = rs.players.at(pid);
                    auto* ps = state.add_players();
                    ps->set_player_id(bp.id);
                    ps->set_position_x(bp.pos_x);
                    ps->set_position_y(bp.pos_y);
                    ps->set_direction_x(bp.dir_x);
                    ps->set_direction_y(bp.dir_y);
                    ps->set_hp(bp.hp);
                    ps->set_max_hp(bp.max_hp);
                    ps->set_alive(bp.alive);
                }
                outbound.push_back({recipient, 4004, state.SerializeAsString()});
            }
        }
    }
    // Snapshot readers and callbacks may now safely acquire rooms_mtx_.
    if (send_cb_) for (const auto& msg : outbound)
        send_cb_(msg.recipient, msg.message, msg.payload);
}

std::string LogicWorker::getSnapshot(RoomId room_id) const {
    std::shared_lock<std::shared_mutex> lock(rooms_mtx_);

    miniarena::BattleSnapshotNotify snap;
    snap.set_room_id(room_id);

    auto it = rooms_.find(room_id);
    if (it == rooms_.end()) return {};
    snap.set_current_tick(it->second.tick);

    for (auto& [pid, bp] : it->second.players) {
        auto* ps = snap.add_players();
        ps->set_player_id(bp.id);
        ps->set_position_x(bp.pos_x);
        ps->set_position_y(bp.pos_y);
        ps->set_direction_x(bp.dir_x);
        ps->set_direction_y(bp.dir_y);
        ps->set_hp(bp.hp);
        ps->set_max_hp(bp.max_hp);
        ps->set_alive(bp.alive);
    }

    std::string data;
    snap.SerializeToString(&data);
    return data;
}

}  // namespace miniarena
