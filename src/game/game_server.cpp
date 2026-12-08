#include "game_server.h"
#include "message_router.h"
#include "session_manager.h"
#include "room_manager.h"
#include "match_manager.h"
#include "battle_manager.h"
#include "logic_worker.h"
#include "storage/mysql_client.h"
#include "storage/redis_client.h"
#include "network/event_loop.h"
#include "network/acceptor.h"
#include "messages.pb.h"

#include <spdlog/spdlog.h>

namespace miniarena {

GameServer::GameServer(const GameConfig& config)
    : config_(config) {}

GameServer::~GameServer() {
    stop();
}

void GameServer::start() {
    if (started_) throw std::logic_error("GameServer already started");
    if (config_.io_threads <= 0 || config_.match_interval_ms <= 0 || config_.battle_max_ticks == 0)
        throw std::invalid_argument("Invalid server thread/timer configuration");
    started_ = true;
    try {
        initStorage();
        initBusiness();
        registerHandlers();
        initNetwork();
        lobby_.start(std::chrono::milliseconds(config_.match_interval_ms), [this] {
            matcher_->tryMatch(0);
            matcher_->tryMatch(1);
            matcher_->tryMatch(2);
            sessions_->cleanupExpired();
            battle_mgr_->retrySettlements();
        });
        for (auto& loop : io_loops_) loop->start();
        acceptor_->start();
        spdlog::info("GameServer started on port {}", acceptor_->port());
    } catch (...) {
        stop();
        throw;
    }
}

void GameServer::stop() {
    if (!started_) return;
    // Stop producers before draining the sole owner of business state.
    if (acceptor_) acceptor_->stop();
    for (auto& loop : io_loops_) loop->stop();
    lobby_.stop();
    // Worker callbacks can only post; a stopped lobby rejects them.
    if (battle_mgr_) battle_mgr_->stop();
    acceptor_.reset();
    io_loops_.clear();
    conn_to_loop_.clear();
    started_ = false;
}

void GameServer::initStorage() {
    mysql_ = std::make_unique<MysqlClient>();
    if (!mysql_->connect(config_.mysql_host, config_.mysql_port,
                         config_.mysql_user, config_.mysql_pass,
                         config_.mysql_db)) {
        throw std::runtime_error("Failed to connect to MySQL");
    }
    if (!mysql_->ensureSchema()) throw std::runtime_error("Failed to initialize MySQL schema");

    redis_ = std::make_unique<RedisClient>();
    if (!redis_->connect(config_.redis_host, config_.redis_port)) {
        throw std::runtime_error("Failed to connect to Redis");
    }
}

void GameServer::initBusiness() {
    sessions_ = std::make_unique<SessionManager>(mysql_.get(), redis_.get());
    rooms_    = std::make_unique<RoomManager>();
    router_   = std::make_unique<MessageRouter>();
    matcher_  = std::make_unique<MatchManager>(
        rooms_.get(), sessions_.get(), redis_.get(), config_.match_room_size);

    battle_mgr_ = std::make_unique<BattleManager>(2, config_.battle_max_ticks);  // 2 logic threads

    // Wire send callback: session → network
    sessions_->setSendCallback([this](ConnectionId conn_id, uint32_t msg_id,
                                       const std::string& payload) {
        sendResponse(conn_id, msg_id, payload);
    });

    // Wire match notify callback
    matcher_->setNotifyCallback([this](PlayerId player_id, uint32_t msg_id,
                                        const std::string& payload) {
        auto* s = sessions_->getByPlayer(player_id);
        if (s) sendResponse(s->conn_id, msg_id, payload);
    });

    // Worker never dereferences a lobby-owned Session.
    battle_mgr_->setSendCallback([this](PlayerId player_id, RoomId room, uint64_t epoch,
                                         uint32_t msg_id, const std::string& payload) {
        lobby_.post([this, player_id, room, epoch, msg_id, payload] {
            if (!sessions_->acceptsBattleDelivery(player_id, room, epoch)) return;
            auto* s = sessions_->getByPlayer(player_id);
            sendResponse(s->conn_id, msg_id, payload);
        });
    });
    battle_mgr_->setSettlementCallbacks(
        [this](std::function<void()> task) { return lobby_.post(std::move(task)); },
        [this](const BattleResult& result) { return mysql_->saveMatchResult(result); },
        [this](const BattleResult& result) {
            if (auto* room = rooms_->getRoom(result.room_id)) room->endBattle();
            for (const auto& p : result.players)
                if (auto* s = sessions_->getByPlayer(p.player_id); s && s->current_room == result.room_id)
                    sessions_->setState(s->session_id, SessionState::SETTLEMENT);
        },
        [this](const BattleResult& result) {
            BattleEndNotify end;
            end.set_room_id(result.room_id);
            end.set_match_id(result.match_id); end.set_mode(result.mode);
            end.set_winner_team(result.winner_team); end.set_team1_score(result.team1_score);
            end.set_team2_score(result.team2_score); end.set_finish_reason(result.finish_reason);
            end.set_duration_sec(static_cast<int32_t>((result.ticks * TickEngine::kTickIntervalMs) / 1000));
            for (const auto& p : result.players) {
                auto* s = sessions_->getByPlayer(p.player_id);
                if (!s || s->current_room != result.room_id) continue;
                BattleSettlementNotify settled;
                settled.set_player_id(p.player_id);
                settled.set_kills(p.kills); settled.set_deaths(p.deaths);
                settled.set_damage_dealt(p.damage_dealt); settled.set_damage_taken(p.damage_taken);
                settled.set_rank(p.rank);
                settled.set_match_id(result.match_id); settled.set_team_id(p.team_id); settled.set_won(p.won);
                if (s->isOnline()) {
                    sendResponse(s->conn_id, 6001, end.SerializeAsString());
                    sendResponse(s->conn_id, 6002, settled.SerializeAsString());
                }
                sessions_->setState(s->session_id, SessionState::IN_LOBBY);
                sessions_->setCurrentRoom(s->session_id, 0);
            }
            rooms_->destroyRoom(result.room_id);
        });
    battle_mgr_->start();
}

void GameServer::initNetwork() {
    io_loops_.clear();
    for (int i = 0; i < config_.io_threads; ++i) {
        io_loops_.push_back(std::make_unique<EventLoop>());
    }

    for (auto& loop : io_loops_) {
        auto* loop_ptr = loop.get();
        loop->setFrameCallback([this, loop_ptr](ConnectionId conn_id, std::vector<Frame> frames) {
            {
                std::lock_guard<std::mutex> lock(conn_mutex_);
                conn_to_loop_[conn_id] = loop_ptr;
            }
            lobby_.post([this, conn_id, frames = std::move(frames)] {
                for (const auto& frame : frames) router_->dispatch(conn_id, frame);
            });
        });
        loop->setDisconnectCallback([this](ConnectionId conn_id) {
            {
                std::lock_guard<std::mutex> lock(conn_mutex_);
                conn_to_loop_.erase(conn_id);
            }
            lobby_.post([this, conn_id] {
                auto* s = sessions_->getByConn(conn_id);
                if (!s) return;
                const bool in_battle = s->state == SessionState::IN_BATTLE ||
                    (s->state == SessionState::RECONNECTING && s->resume_state == SessionState::IN_BATTLE);
                const auto epoch = s->connection_epoch;
                const auto player = s->player_id;
                const auto room = s->current_room;
                sessions_->markDisconnected(conn_id);
                if (in_battle && room > 0) battle_mgr_->onPlayerDisconnect(player, room, epoch);
            });
        });
    }

    // Build pointer list for Acceptor
    std::vector<EventLoop*> loop_ptrs;
    for (auto& loop : io_loops_) {
        loop_ptrs.push_back(loop.get());
    }
    acceptor_ = std::make_unique<Acceptor>(config_.listen_port, loop_ptrs);
}

void GameServer::registerHandlers() {
    // Login (1001)
    router_->registerHandler(1001, [this](ConnectionId conn_id, const Frame& frame) {
        // login_handler - silent in production
        miniarena::LoginRequest req;
        bool ok = req.ParseFromString(frame.payload);
        // parse result - silent in production
        if (!ok) return;

        auto result = sessions_->login(conn_id, req.username(), req.password());

        miniarena::LoginResponse resp;
        resp.set_error_code(result.error_code);
        resp.set_session_id(result.session_id);
        resp.set_player_id(result.player_id);
        resp.set_error_msg(result.error_msg);

        std::string data;
        resp.SerializeToString(&data);
        sendResponse(conn_id, 1002, data);

        if (result.error_code == 0) {
            sessions_->setState(result.session_id, SessionState::IN_LOBBY);
        }
    });

    // Heartbeat (1101)
    router_->registerHandler(1101, [this](ConnectionId conn_id, const Frame&) {
        auto* s = sessions_->getByConn(conn_id);
        if (!s) {
            // Not logged in — ignore heartbeat or close
            return;
        }
        sessions_->heartbeat(s->session_id);

        miniarena::HeartbeatResponse resp;
        resp.set_server_time_ms(
            std::chrono::duration_cast<std::chrono::milliseconds>(
                Clock::now().time_since_epoch()).count());

        std::string data;
        resp.SerializeToString(&data);
        sendResponse(conn_id, 1102, data);
    });

    // MatchStart (2001)
    router_->registerHandler(2001, [this](ConnectionId conn_id, const Frame& frame) {
        auto* s = sessions_->getByConn(conn_id);
        if (!s || s->state != SessionState::IN_LOBBY) {
            miniarena::MatchStartResponse resp;
            resp.set_error_code(20002);
            resp.set_error_msg("Not logged in");
            std::string data;
            resp.SerializeToString(&data);
            sendResponse(conn_id, 2002, data);
            return;
        }

        miniarena::MatchStartRequest req;
        req.ParseFromString(frame.payload);

        int mode = req.mode();
        int err = matcher_->joinQueue(s->player_id, mode);

        miniarena::MatchStartResponse resp;
        resp.set_error_code(err);
        std::string data;
        resp.SerializeToString(&data);
        sendResponse(conn_id, 2002, data);
    });

    // MatchCancel (2003)
    router_->registerHandler(2003, [this](ConnectionId conn_id, const Frame&) {
        auto* s = sessions_->getByConn(conn_id);
        if (!s || s->state != SessionState::MATCHING) return;
        matcher_->leaveQueue(s->player_id);
    });

    // EnterRoom (3001)
    router_->registerHandler(3001, [this](ConnectionId conn_id, const Frame& frame) {
        auto* s = sessions_->getByConn(conn_id);
        miniarena::EnterRoomResponse resp;

        if (!s || (s->state != SessionState::IN_LOBBY && s->state != SessionState::IN_ROOM)) {
            resp.set_error_code(20002);
            resp.set_error_msg("Not logged in");
        } else {
            miniarena::EnterRoomRequest req;
            req.ParseFromString(frame.payload);

            auto* room = rooms_->getRoom(req.room_id());
            if (!room) {
                resp.set_error_code(40001);
                resp.set_error_msg("Room not found");
            } else {
                int err = room->addPlayer(s->player_id, s->username);
                resp.set_error_code(err);
                if (err == 0) {
                    resp.set_room_id(req.room_id());
                    sessions_->setCurrentRoom(s->session_id, req.room_id());
                    sessions_->setState(s->session_id, SessionState::IN_ROOM);
                }
            }
        }

        std::string data;
        resp.SerializeToString(&data);
        sendResponse(conn_id, 3002, data);
    });

    // PlayerReady (3003)
    router_->registerHandler(3003, [this](ConnectionId conn_id, const Frame&) {
        auto* s = sessions_->getByConn(conn_id);
        if (!s || s->state != SessionState::IN_ROOM || s->current_room == 0) return;

        auto* room = rooms_->getRoom(s->current_room);
        if (!room) return;

        room->playerReady(s->player_id);

        // Do not start a room whose ready members have lost their transport.
        for (const auto& [pid, info] : room->players()) {
            auto* member = sessions_->getByPlayer(pid);
            if (!member || !member->isOnline()) return;
        }
        // If all ready, start battle
        if (room->startBattle()) {
            battle_mgr_->startBattle(room, sessions_.get());

            miniarena::BattleStartNotify notify;
            notify.set_room_id(room->id());
            notify.set_countdown_ms(0);
            notify.set_mode(static_cast<int>(room->mode()));
            std::string data;
            notify.SerializeToString(&data);

            for (auto& [pid, info] : room->players()) {
                auto* ps = sessions_->getByPlayer(pid);
                if (ps) {
                    sendResponse(ps->conn_id, 3004, data);
                }
            }
        }
    });

    // PlayerMove (4001)
    router_->registerHandler(4001, [this](ConnectionId conn_id, const Frame& frame) {
        auto* s = sessions_->getByConn(conn_id);
        if (!s || s->state != SessionState::IN_BATTLE) return;

        miniarena::PlayerMoveRequest req;
        if (!req.ParseFromString(frame.payload)) return;

        Command cmd;
        cmd.type = CommandType::MOVE;
        cmd.player_id = s->player_id;
        cmd.sequence = frame.sequence;
        cmd.connection_epoch = s->connection_epoch;
        cmd.move_dir_x = req.direction_x();
        cmd.move_dir_y = req.direction_y();
        battle_mgr_->dispatchCommand(s->current_room, cmd);
    });

    // PlayerAttack (4002)
    router_->registerHandler(4002, [this](ConnectionId conn_id, const Frame& frame) {
        auto* s = sessions_->getByConn(conn_id);
        if (!s || s->state != SessionState::IN_BATTLE) return;

        miniarena::PlayerAttackRequest req;
        if (!req.ParseFromString(frame.payload)) return;

        Command cmd;
        cmd.type = CommandType::ATTACK;
        cmd.player_id = s->player_id;
        cmd.sequence = frame.sequence;
        cmd.connection_epoch = s->connection_epoch;
        cmd.target_id = req.target_id();
        battle_mgr_->dispatchCommand(s->current_room, cmd);
    });

    // PlayerSkill (4003)
    router_->registerHandler(4003, [this](ConnectionId conn_id, const Frame& frame) {
        auto* s = sessions_->getByConn(conn_id);
        if (!s || s->state != SessionState::IN_BATTLE) return;

        miniarena::PlayerSkillRequest req;
        if (!req.ParseFromString(frame.payload)) return;

        Command cmd;
        cmd.type = CommandType::SKILL;
        cmd.player_id = s->player_id;
        cmd.sequence = frame.sequence;
        cmd.connection_epoch = s->connection_epoch;
        cmd.skill_id = req.skill_id();
        cmd.target_id = req.target_id();
        cmd.skill_target_x = req.target_x();
        cmd.skill_target_y = req.target_y();
        battle_mgr_->dispatchCommand(s->current_room, cmd);
    });

    // Publish the restored authoritative state; clients must not infer it from an old room hint.
    auto fill_reconnect = [](miniarena::ReconnectResponse& response, const Session& session) {
        response.set_room_id(session.current_room);
        switch (session.state) {
        case SessionState::IN_BATTLE: response.set_state("battle"); break;
        case SessionState::IN_ROOM: response.set_state("room"); break;
        case SessionState::SETTLEMENT: response.set_state("settlement"); break;
        default: response.set_state("lobby"); break;
        }
    };
    // ReconnectRequest (5001)
    router_->registerHandler(5001, [this, fill_reconnect](ConnectionId conn_id, const Frame& frame) {
        miniarena::ReconnectRequest req;
        if (!req.ParseFromString(frame.payload)) return;

        // room_id is only a client hint: the session owns authoritative routing.
        auto* previous = sessions_->getBySession(req.session_id());
        if (!previous || previous->player_id != req.player_id()) {
            miniarena::ReconnectResponse denied;
            denied.set_error_code(20002);
            denied.set_error_msg("Session identity mismatch");
            sendResponse(conn_id, 5002, denied.SerializeAsString());
            return;
        }
        auto result = sessions_->tryReconnect(req.session_id(), conn_id);
        if (result.error_code != 0) {
            miniarena::ReconnectResponse response;
            response.set_error_code(result.error_code);
            response.set_error_msg(result.error_msg);
            sendResponse(conn_id, 5002, response.SerializeAsString());
            return;
        }
        auto* s = sessions_->getBySession(result.session_id);
        const auto sid = s->session_id, epoch = s->connection_epoch;
        if (s->resume_state != SessionState::IN_BATTLE) {
            auto* room = rooms_->getRoom(s->current_room);
            bool room_exists = (s->resume_state == SessionState::IN_ROOM || s->resume_state == SessionState::SETTLEMENT) &&
                               room && room->players().contains(s->player_id);
            sessions_->finishReconnect(sid, epoch, room_exists);
            miniarena::ReconnectResponse response;
            fill_reconnect(response, *s);
            sendResponse(conn_id, 5002, response.SerializeAsString());
            return;
        }
        battle_mgr_->reconnect(s->player_id, s->current_room, epoch,
            [this, sid, epoch, conn_id, fill_reconnect](bool restored, std::string snapshot) {
                lobby_.post([this, sid, epoch, conn_id, fill_reconnect, restored, snapshot = std::move(snapshot)] {
                    auto* current = sessions_->getBySession(sid);
                    const bool battle_restored = restored && current && current->resume_state == SessionState::IN_BATTLE;
                    const bool settling = current && current->resume_state == SessionState::SETTLEMENT &&
                                          rooms_->getRoom(current->current_room);
                    if (!sessions_->finishReconnect(sid, epoch, battle_restored || settling)) return;
                    miniarena::ReconnectResponse response;
                    if (!battle_restored && !settling) {
                        response.set_error_code(40001);
                        response.set_error_msg("Battle unavailable; session restored to lobby");
                    }
                    fill_reconnect(response, *current);
                    // FIFO enqueue: acknowledgement, snapshot, then worker Tick messages.
                    sendResponse(conn_id, 5002, response.SerializeAsString());
                    if (battle_restored) sendResponse(conn_id, 5003, snapshot);
                });
            });
    });
}

void GameServer::sendResponse(ConnectionId conn_id, uint32_t msg_id,
                               const std::string& payload) {
    auto data = FrameCodec::encode(msg_id, 0, 0, payload);

    std::lock_guard<std::mutex> lock(conn_mutex_);
    auto it = conn_to_loop_.find(conn_id);
    if (it != conn_to_loop_.end()) {
        it->second->sendToConnection(conn_id, data);
    }
}

void GameServer::onConnectionAccepted(ConnectionId conn_id, EventLoop* loop) {
    std::lock_guard<std::mutex> lock(conn_mutex_);
    conn_to_loop_[conn_id] = loop;
}

}  // namespace miniarena
