#include "battle_manager.h"
#include "logic_worker.h"
#include "session_manager.h"
#include "room_manager.h"
#include "storage/mysql_client.h"
#include "messages.pb.h"

#include <spdlog/spdlog.h>
#include <algorithm>
#include <thread>
#include <sys/random.h>
#include <cerrno>

namespace miniarena {

BattleManager::BattleManager(int logic_threads, uint64_t max_ticks) : max_ticks_(max_ticks) {
    if (logic_threads <= 0) throw std::invalid_argument("Logic threads must be positive");
    for (int i = 0; i < logic_threads; ++i) {
        auto w = std::make_unique<LogicWorker>(i);
        w->setFinishCallback([this](BattleResult result) {
            if (post_) post_([this, result = std::move(result)]() mutable { acceptResult(std::move(result)); });
        });
        workers_.push_back(std::move(w));
    }
}

BattleManager::~BattleManager() { stop(); }

void BattleManager::start() {
    try { for (auto& worker : workers_) worker->start(); }
    catch (...) { stop(); throw; }
}

void BattleManager::stop() {
    for (auto& worker : workers_) worker->stop();
}

LogicWorker* BattleManager::assignWorker(RoomId room_id) {
    size_t idx = room_id % workers_.size();
    return workers_[idx].get();
}

void BattleManager::setSendCallback(SendCallback cb) {
    send_cb_ = std::move(cb);
    for (auto& w : workers_) {
        w->setSendCallback(send_cb_);
    }
}

void BattleManager::startBattle(Room* room, SessionManager* sessions) {
    RoomId rid = room->id();
    if (room_to_worker_.contains(rid)) return;

    // Build BattlePlayers from room's players
    std::unordered_map<PlayerId, BattlePlayer> bp_map;
    for (auto& [pid, info] : room->players()) {
        BattlePlayer bp;
        bp.id       = pid;
        if (auto* session = sessions->getByPlayer(pid)) bp.connection_epoch = session->connection_epoch;
        bp.username = info.username;
        // Spread players in a small area
        bp.pos_x = static_cast<float>(bp_map.size() * 50.0f);
        bp.pos_y = 0.0f;
        bp_map[pid] = bp;
    }

    // Assign to LogicWorker
    auto* worker = assignWorker(rid);
    auto match_id = newMatchId();
    const auto player_count = bp_map.size();
    worker->addRoom(room, std::move(bp_map), match_id, max_ticks_);
    match_ids_[rid] = std::move(match_id);
    room_to_worker_[rid] = worker;

    // Update session states
    for (auto& [pid, info] : room->players()) {
        auto* s = sessions->getByPlayer(pid);
        if (s) {
            sessions->setState(s->session_id, SessionState::IN_BATTLE);
        }
    }

    spdlog::info("Battle started: room {} on LogicWorker {}, {} players",
                 rid, worker->id(), player_count);
}

std::string BattleManager::newMatchId() {
    unsigned char bytes[16];
    size_t filled = 0;
    while (filled < sizeof(bytes)) {
        auto n = getrandom(bytes + filled, sizeof(bytes) - filled, 0);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) throw std::runtime_error("Cannot generate match identity");
        filled += static_cast<size_t>(n);
    }
    static constexpr char hex[] = "0123456789abcdef";
    std::string id;
    for (auto byte : bytes) { id += hex[byte >> 4]; id += hex[byte & 15]; }
    return id;
}

void BattleManager::endBattle(RoomId room_id) {
    if (auto it = room_to_worker_.find(room_id); it != room_to_worker_.end())
        it->second->finishRoom(room_id);
}

void BattleManager::setSettlementCallbacks(Post post, Persist persist,
                                           ResultCallback settling, ResultCallback committed) {
    post_ = std::move(post); persist_ = std::move(persist);
    settling_ = std::move(settling); committed_ = std::move(committed);
}

void BattleManager::acceptResult(BattleResult result) {
    auto id = match_ids_.find(result.room_id);
    if (id == match_ids_.end() || id->second != result.match_id || pending_.contains(result.room_id)) return;
    const auto room_id = result.room_id;
    pending_.emplace(room_id, PendingSettlement{std::move(result)});
    if (settling_) settling_(pending_.at(room_id).result);
    retrySettlements();
}

void BattleManager::retrySettlements() {
    const auto now = std::chrono::steady_clock::now();
    for (auto it = pending_.begin(); it != pending_.end();) {
        auto& pending = it->second;
        if (pending.conflict || now < pending.next_attempt) { ++it; continue; }
        SaveResult saved = SaveResult::RetryableFailure;
        try { if (persist_) saved = persist_(pending.result); }
        catch (const std::exception& e) { spdlog::error("Settlement store exception: {}", e.what()); }
        if (saved == SaveResult::Stored || saved == SaveResult::AlreadyStored) {
            if (committed_) committed_(pending.result);
            room_to_worker_.at(it->first)->removeRoom(it->first);
            room_to_worker_.erase(it->first);
            match_ids_.erase(it->first);
            it = pending_.erase(it);
        } else {
            pending.conflict = saved == SaveResult::Conflict;
            pending.attempts = std::min(pending.attempts + 1, 6u);
            pending.next_attempt = now + std::chrono::milliseconds(100 * (1u << pending.attempts));
            spdlog::warn("Settlement {} retained: {}", pending.result.match_id,
                         pending.conflict ? "conflicting result; manual intervention required" : "storage failure; retry scheduled");
            ++it;
        }
    }
}

void BattleManager::dispatchCommand(RoomId room_id, Command cmd) {
    auto it = room_to_worker_.find(room_id);
    if (it == room_to_worker_.end()) return;
    cmd.room_id = room_id;
    it->second->pushCommand(std::move(cmd));
}

void BattleManager::onPlayerDisconnect(PlayerId player_id, RoomId room_id, uint64_t epoch) {
    auto it = room_to_worker_.find(room_id);
    if (it == room_to_worker_.end()) return;
    it->second->markDisconnected(player_id, room_id, epoch);
    spdlog::info("Battle: player {} disconnected from room {}", player_id, room_id);
}

void BattleManager::reconnect(PlayerId player, RoomId room, uint64_t epoch,
                               std::function<void(bool, std::string)> completion) {
    auto it = room_to_worker_.find(room);
    if (it == room_to_worker_.end()) { completion(false, {}); return; }
    it->second->reconnect(player, room, epoch, std::move(completion));
}

}  // namespace miniarena
