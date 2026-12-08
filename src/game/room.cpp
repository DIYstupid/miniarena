#include "room.h"
#include <stdexcept>

namespace miniarena {

Room::Room(RoomId id, int max_players, ModeId mode)
    : room_id_(id), mode_(mode), max_players_(max_players) {
    if (mode == ModeId::CoopPve && (max_players < 2 || max_players > 4)) throw std::invalid_argument("PvE room capacity must be 2-4");
    if (mode == ModeId::TeamPvp && max_players != 4) throw std::invalid_argument("PvP room capacity must be four");
}

int Room::addPlayer(PlayerId player_id, const std::string& username) {
    if (state_ != RoomState::CREATED && state_ != RoomState::WAITING_PLAYERS) {
        return 40003;  // wrong state
    }
    // Repeated EnterRoom must not reset readiness or consume another slot.
    if (hasPlayer(player_id)) return 0;
    if (isFull()) {
        return 40002;  // room full
    }

    players_[player_id] = {player_id, username, false};

    if (state_ == RoomState::CREATED) {
        state_ = RoomState::WAITING_PLAYERS;
    }
    return 0;
}

void Room::removePlayer(PlayerId player_id) {
    auto it = players_.find(player_id);
    if (it == players_.end()) return;
    if (it->second.ready) --ready_count_;
    players_.erase(it);
}

void Room::playerReady(PlayerId player_id) {
    if (state_ != RoomState::WAITING_PLAYERS && state_ != RoomState::LOADING) return;
    auto it = players_.find(player_id);
    if (it == players_.end()) return;
    if (!it->second.ready) {
        it->second.ready = true;
        ++ready_count_;
    }
}

bool Room::allReady() const {
    return ready_count_ == static_cast<int>(players_.size()) &&
           !players_.empty();
}

void Room::startLoading() {
    if (state_ == RoomState::WAITING_PLAYERS && isFull()) {
        state_ = RoomState::LOADING;
    }
}

bool Room::startBattle() {
    if (!isFull() || !allReady()) return false;
    // The ready handler is also used by clients without a loading handshake.
    if (state_ == RoomState::WAITING_PLAYERS) startLoading();
    if (state_ != RoomState::LOADING) return false;
    state_ = RoomState::RUNNING;
    return true;
}

void Room::endBattle() {
    if (state_ == RoomState::RUNNING) {
        state_ = RoomState::SETTLING;
    }
}

void Room::destroy() {
    state_ = RoomState::DESTROYED;
    players_.clear();
    ready_count_ = 0;
}

bool Room::hasPlayer(PlayerId pid) const {
    return players_.find(pid) != players_.end();
}

}  // namespace miniarena
