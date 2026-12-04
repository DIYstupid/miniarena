#include "session_manager.h"
#include "storage/mysql_client.h"
#include "storage/redis_client.h"
#include "messages.pb.h"

#include <spdlog/spdlog.h>
#include <random>
#include <sstream>

namespace miniarena {

SessionManager::SessionManager(MysqlClient* mysql, RedisClient* redis, PlayerLookup lookup, Now now)
    : lookup_(std::move(lookup)), now_(std::move(now)), mysql_(mysql), redis_(redis) {}

uint64_t SessionManager::generateSessionId() {
    static thread_local std::mt19937_64 rng(std::random_device{}());
    return rng();
}

void SessionManager::kickDuplicate(PlayerId player_id) {
    auto it = player_map_.find(player_id);
    if (it == player_map_.end()) return;

    uint64_t old_sid = it->second;
    auto sit = sessions_.find(old_sid);
    if (sit != sessions_.end()) {
        spdlog::info("Kicking duplicate session {} for player {}", old_sid, player_id);
        // Notify old connection
        miniarena::LoginResponse resp;
        resp.set_error_code(20003);
        resp.set_error_msg("Duplicate login - kicked");
        std::string data;
        resp.SerializeToString(&data);
        sendTo(sit->second.conn_id, 1002, data);
        // Remove old session
        conn_map_.erase(sit->second.conn_id);
        removeFromRedis(old_sid);
        sessions_.erase(sit);
    }
    player_map_.erase(it);
}

LoginResult SessionManager::login(ConnectionId conn_id,
                                   const std::string& username,
                                   const std::string& password) {
    // silent in production
    LoginResult result;

    if (getByConn(conn_id)) return {20003, 0, 0, "Connection already authenticated"};
    std::optional<PlayerRecord> player;
    if (lookup_) player = lookup_(username, password);
    else {
        if (!mysql_ || !redis_) return {20001, 0, 0, "Account store unavailable"};
        // 1. Try Redis player cache first
        auto cached_pid = redis_->getCachedPlayer(username);
        if (cached_pid) {
            // Cache hit — fetch from MySQL for full record (password check needs it)
            player = mysql_->getPlayer(username);
        }

        if (!player) {
            // Cache miss or stale — MySQL lookup
            player = mysql_->getPlayer(username);
            if (!player) {
                // Auto-register
                uint64_t pid = mysql_->createPlayer(username, password);
                if (pid == 0) {
                    result.error_code = 20001;
                    result.error_msg = "Failed to create player";
                    return result;
                }
                // Cache the new player in Redis
                redis_->cachePlayer(username, pid);
                player = mysql_->getPlayer(username);
                if (!player) {
                    result.error_code = 20001;
                    result.error_msg = "Player creation failed";
                    return result;
                }
            } else {
                // Found via MySQL — populate Redis cache
                redis_->cachePlayer(username, player->id);
            }
        }

    }
    if (!player) return {20001, 0, 0, "Account not found"};

    // 2. Verify password
    if (player->password_hash != password) {
        result.error_code = 20001;
        result.error_msg = "Invalid password";
        return result;
    }

    if (auto* old = getByPlayer(player->id); old &&
        (old->state == SessionState::IN_BATTLE || old->state == SessionState::SETTLEMENT ||
         old->state == SessionState::RECONNECTING ||
         (old->state == SessionState::DISCONNECTED && (old->resume_state == SessionState::IN_BATTLE || old->resume_state == SessionState::SETTLEMENT) &&
          now_() - old->disconnected_at < std::chrono::seconds(30))))
        return {20003, 0, 0, "Battle session exists; use reconnect"};
    // 3. Kick duplicate
    kickDuplicate(player->id);

    // 4. Create session
    uint64_t sid;
    do { sid = generateSessionId(); } while (sid == 0 || sessions_.contains(sid));
    Session s;
    s.session_id = sid;
    s.player_id  = player->id;
    s.conn_id    = conn_id;
    s.username   = player->username;
    s.state      = SessionState::AUTHENTICATED;
    s.login_time = now_();
    s.last_active = s.login_time;

    sessions_[sid] = s;
    conn_map_[conn_id] = sid;
    player_map_[player->id] = sid;

    saveToRedis(s);
    if (mysql_) mysql_->recordLogin(player->id);

    result.error_code = 0;
    result.session_id = sid;
    result.player_id  = player->id;
    return result;
}

void SessionManager::logout(uint64_t session_id) {
    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) return;

    spdlog::info("Player {} logout, session={}", it->second.username, session_id);
    conn_map_.erase(it->second.conn_id);
    player_map_.erase(it->second.player_id);
    removeFromRedis(session_id);
    sessions_.erase(it);
}

void SessionManager::heartbeat(uint64_t session_id) {
    auto it = sessions_.find(session_id);
    if (it == sessions_.end()) return;
    it->second.last_active = now_();
}

Session* SessionManager::getByConn(ConnectionId conn_id) {
    auto it = conn_map_.find(conn_id);
    if (it == conn_map_.end()) return nullptr;
    auto sit = sessions_.find(it->second);
    return sit != sessions_.end() ? &sit->second : nullptr;
}

Session* SessionManager::getBySession(uint64_t session_id) {
    auto it = sessions_.find(session_id);
    return it != sessions_.end() ? &it->second : nullptr;
}

Session* SessionManager::getByPlayer(PlayerId player_id) {
    auto it = player_map_.find(player_id);
    if (it == player_map_.end()) return nullptr;
    auto sit = sessions_.find(it->second);
    return sit != sessions_.end() ? &sit->second : nullptr;
}

bool SessionManager::setState(uint64_t session_id, SessionState new_state) {
    auto* s = getBySession(session_id);
    if (!s) return false;
    if (s->state == SessionState::DISCONNECTED || s->state == SessionState::RECONNECTING)
        s->resume_state = new_state; // Game transitions do not resurrect a dead transport.
    else s->state = new_state;
    saveToRedis(*s);
    return true;
}

bool SessionManager::setMatchMode(uint64_t session_id, int32_t mode) {
    auto* s = getBySession(session_id);
    if (!s) return false;
    s->match_mode = mode;
    return true;
}

bool SessionManager::setCurrentRoom(uint64_t session_id, uint64_t room_id) {
    auto* s = getBySession(session_id);
    if (!s) return false;
    s->current_room = room_id;
    saveToRedis(*s);
    return true;
}

void SessionManager::cleanupExpired() {
    auto now = now_();
    for (auto it = sessions_.begin(); it != sessions_.end(); ) {
        auto elapsed = std::chrono::duration_cast<std::chrono::seconds>(
            now - it->second.last_active).count();
        if (elapsed > 3600) {  // 1 hour TTL
            spdlog::info("Session {} expired for player {}",
                         it->second.session_id, it->second.username);
            conn_map_.erase(it->second.conn_id);
            player_map_.erase(it->second.player_id);
            removeFromRedis(it->second.session_id);
            it = sessions_.erase(it);
        } else {
            ++it;
        }
    }
}

void SessionManager::markDisconnected(ConnectionId conn_id) {
    auto* s = getByConn(conn_id);
    if (!s) return;
    if (s->state != SessionState::RECONNECTING) {
        s->resume_state = s->state;
        s->disconnected_at = now_();
    }
    s->state = SessionState::DISCONNECTED;
    conn_map_.erase(conn_id); // Old heartbeat, input and close callbacks lose authority.
    s->conn_id = 0;
    s->last_active = now_();
    saveToRedis(*s);
}

LoginResult SessionManager::tryReconnect(uint64_t session_id, ConnectionId new_conn_id) {
    LoginResult result;
    auto* s = getBySession(session_id);
    if (!s) {
        result.error_code = 20002;
        result.error_msg = "Session not found";
        return result;
    }
    if (getByConn(new_conn_id)) return {20003, 0, 0, "Connection already authenticated"};
    if (s->state != SessionState::DISCONNECTED) {
        result.error_code = 20003;
        result.error_msg = "Session not in disconnected state";
        return result;
    }

    if (now_() - s->disconnected_at >= std::chrono::seconds(30))
        return {20002, 0, 0, "Reconnect window expired"};

    // Restore: rebind connection, restore state
    conn_map_.erase(s->conn_id);
    s->conn_id = new_conn_id;
    conn_map_[new_conn_id] = session_id;
    ++s->connection_epoch;
    s->state = SessionState::RECONNECTING;
    s->last_active = now_();
    saveToRedis(*s);

    result.error_code = 0;
    result.session_id = session_id;
    result.player_id  = s->player_id;
    return result;
}

bool SessionManager::finishReconnect(uint64_t sid, uint64_t epoch, bool restored) {
    auto* s = getBySession(sid);
    if (!s || s->state != SessionState::RECONNECTING || s->connection_epoch != epoch) return false;
    if (s->resume_state == SessionState::IN_BATTLE && restored) s->state = SessionState::IN_BATTLE;
    else if (s->resume_state == SessionState::SETTLEMENT && restored) s->state = SessionState::SETTLEMENT;
    else if (s->resume_state == SessionState::IN_ROOM && restored) s->state = SessionState::IN_ROOM;
    else {
        s->state = SessionState::IN_LOBBY;
        s->current_room = 0;
        s->match_mode = 0;
    }
    saveToRedis(*s);
    return true;
}

bool SessionManager::acceptsBattleDelivery(PlayerId player, uint64_t room, uint64_t epoch) {
    auto* s = getByPlayer(player);
    return s && s->state == SessionState::IN_BATTLE && s->current_room == room &&
           s->connection_epoch == epoch;
}

void SessionManager::saveToRedis(const Session& s) {
    if (!redis_) return;
    std::ostringstream oss;
    oss << static_cast<int>(s.state) << "|"
        << s.player_id << "|"
        << s.conn_id << "|"
        << s.username << "|"
        << s.current_room << "|"
        << s.match_mode;
    redis_->setSession(s.session_id, oss.str());
    redis_->setOnline(s.player_id, s.session_id);
}

void SessionManager::removeFromRedis(uint64_t session_id) {
    if (!redis_) return;
    auto it = sessions_.find(session_id);
    if (it != sessions_.end()) {
        redis_->delOnline(it->second.player_id);
    }
    redis_->delSession(session_id);
}

void SessionManager::sendTo(ConnectionId conn_id, uint32_t msg_id,
                             const std::string& payload) {
    if (send_cb_) {
        send_cb_(conn_id, msg_id, payload);
    }
}

}  // namespace miniarena
