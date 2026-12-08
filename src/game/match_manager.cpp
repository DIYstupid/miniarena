#include "match_manager.h"
#include "room_manager.h"
#include "session_manager.h"
#include "storage/redis_client.h"
#include "messages.pb.h"
#include <algorithm>
#include <stdexcept>
#include <unordered_set>
namespace miniarena {
MatchManager::MatchManager(RoomManager* rooms, SessionManager* sessions, RedisClient* redis,
                           int default_room_size, MatchQueueBackend backend)
    : rooms_(rooms), sessions_(sessions), redis_(redis), room_size_(default_room_size), queue_(std::move(backend)) {
    if (room_size_ <= 0) throw std::invalid_argument("Invalid match room size");
    if (!queue_.push || !queue_.pop || !queue_.size) {
        if (!redis_) throw std::invalid_argument("Missing matchmaking backend");
        queue_.push = [redis](int mode, PlayerId id) { return redis->pushMatchQueue(mode, id); };
        queue_.pop = [redis](int mode) { return redis->popMatchQueue(mode); };
        queue_.size = [redis](int mode) { return redis->matchQueueSize(mode); };
    }
}
int MatchManager::joinQueue(PlayerId player_id, int mode) {
    if (mode != 0 && mode != 1 && mode != 2) return 40003;
    auto* s = sessions_->getByPlayer(player_id);
    if (!s) return 20002;
    if (s->state == SessionState::MATCHING && s->match_mode == mode) return 0;
    if (s->state != SessionState::IN_LOBBY) return 40003;
    if (!queue_.push(mode, player_id)) return 50001;
    sessions_->setMatchMode(s->session_id, mode);
    sessions_->setState(s->session_id, SessionState::MATCHING);
    return 0;
}
int MatchManager::leaveQueue(PlayerId player_id) {
    auto* s = sessions_->getByPlayer(player_id);
    if (!s || s->state != SessionState::MATCHING) return 0;
    std::erase(waiting_[s->match_mode], player_id);
    sessions_->setMatchMode(s->session_id, 0);
    sessions_->setState(s->session_id, SessionState::IN_LOBBY);
    return 0;
}
RoomId MatchManager::tryMatch(int mode) {
    if (mode != 0 && mode != 1 && mode != 2) return 0;
    auto& waiting = waiting_[mode];
    auto eligible = [&](PlayerId pid) {
        auto* s = sessions_->getByPlayer(pid);
        return s && s->state == SessionState::MATCHING && s->match_mode == mode;
    };
    std::erase_if(waiting, [&](PlayerId pid) { return !eligible(pid); });
    std::unordered_set<PlayerId> present(waiting.begin(), waiting.end());
    // Snapshot budget, nonblocking pop: queue growth cannot monopolize the lobby.
    const int available = std::clamp(queue_.size(mode), 0, 256);
    for (int i = 0; i < available; ++i) {
        auto pid = queue_.pop(mode);
        if (!pid) break;
        if (eligible(*pid) && present.insert(*pid).second) waiting.push_back(*pid);
    }
    const size_t minimum = mode == 2 ? 2 : mode == 1 ? 4 : static_cast<size_t>(room_size_);
    RoomId first = 0;
    while (waiting.size() >= minimum) {
        const size_t required = mode == 2 ? std::min(size_t{4}, waiting.size()) : minimum;
        auto rid = rooms_->createRoom(static_cast<int>(required), static_cast<ModeId>(mode));
        if (!first) first = rid;
        auto* room = rooms_->getRoom(rid);
        for (size_t i = 0; i < required; ++i) {
            auto* s = sessions_->getByPlayer(waiting[i]);
            room->addPlayer(s->player_id, s->username);
            sessions_->setCurrentRoom(s->session_id, rid);
            sessions_->setState(s->session_id, SessionState::IN_ROOM);
        }
        MatchSuccessNotify notify;
        notify.set_room_id(rid); notify.set_mode(mode); notify.set_server_addr("127.0.0.1:9000");
        if (notify_cb_) for (size_t i = 0; i < required; ++i) notify_cb_(waiting[i], 2004, notify.SerializeAsString());
        waiting.erase(waiting.begin(), waiting.begin() + required);
    }
    return first;
}
} // namespace miniarena
