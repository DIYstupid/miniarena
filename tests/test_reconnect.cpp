#include <gtest/gtest.h>
#include <future>
#include "game/session_manager.h"
#include "game/logic_worker.h"
#include "game/lobby_executor.h"
#include "game/battle_manager.h"
#include "messages.pb.h"

using namespace miniarena;
using namespace std::chrono_literals;

class ReconnectSession : public ::testing::Test {
protected:
    Clock::time_point now = Clock::now();
    SessionManager sessions{nullptr, nullptr,
        [](const std::string& name, const std::string&) -> std::optional<PlayerRecord> {
            PlayerRecord p; p.id = name == "alice" ? 1 : 2; p.username = name; p.password_hash = "pass";
            return p;
        }, [this] { return now; }};
    uint64_t battle() {
        auto login = sessions.login(10, "alice", "pass");
        EXPECT_EQ(login.error_code, 0);
        sessions.setState(login.session_id, SessionState::IN_BATTLE);
        sessions.setCurrentRoom(login.session_id, 7);
        return login.session_id;
    }
};

TEST_F(ReconnectSession, BattleStateRestoresOnlyAfterSnapshotBarrier) {
    auto sid = battle();
    sessions.markDisconnected(10);
    EXPECT_EQ(sessions.getByConn(10), nullptr);
    ASSERT_EQ(sessions.tryReconnect(sid, 11).error_code, 0);
    auto* s = sessions.getBySession(sid);
    EXPECT_EQ(s->state, SessionState::RECONNECTING);
    EXPECT_EQ(s->connection_epoch, 2);
    EXPECT_FALSE(sessions.acceptsBattleDelivery(1, 7, 2));
    EXPECT_TRUE(sessions.finishReconnect(sid, 2, true));
    EXPECT_EQ(s->state, SessionState::IN_BATTLE);
    EXPECT_TRUE(sessions.acceptsBattleDelivery(1, 7, 2));
    EXPECT_FALSE(sessions.acceptsBattleDelivery(1, 7, 1));
    EXPECT_FALSE(sessions.acceptsBattleDelivery(1, 8, 2));
    sessions.markDisconnected(10); // Delayed old connection close cannot detach the new one.
    EXPECT_EQ(sessions.getByConn(11), s);
    EXPECT_EQ(s->state, SessionState::IN_BATTLE);
}

TEST_F(ReconnectSession, OldCompletionCannotFinishSecondReconnect) {
    auto sid = battle(); sessions.markDisconnected(10);
    ASSERT_EQ(sessions.tryReconnect(sid, 11).error_code, 0);
    sessions.markDisconnected(11);
    EXPECT_FALSE(sessions.finishReconnect(sid, 2, true));
    ASSERT_EQ(sessions.tryReconnect(sid, 12).error_code, 0);
    EXPECT_FALSE(sessions.finishReconnect(sid, 2, true));
    EXPECT_TRUE(sessions.finishReconnect(sid, 3, true));
    EXPECT_EQ(sessions.getBySession(sid)->conn_id, 12);
}

TEST_F(ReconnectSession, ExpiryUsesDisconnectTimeAndRejectsExactDeadline) {
    auto sid = battle(); sessions.markDisconnected(10);
    now += 29s;
    sessions.markDisconnected(10); // Duplicate cannot extend the deadline.
    sessions.heartbeat(sid); // Nor can unrelated last_active updates.
    now += 1s;
    EXPECT_NE(sessions.tryReconnect(sid, 11).error_code, 0);
    EXPECT_EQ(sessions.getBySession(sid)->state, SessionState::DISCONNECTED);
}

TEST_F(ReconnectSession, OccupiedConnectionAndParallelReconnectAreRejected) {
    auto sid = battle(); sessions.markDisconnected(10);
    ASSERT_EQ(sessions.login(20, "bob", "pass").error_code, 0);
    EXPECT_NE(sessions.tryReconnect(sid, 20).error_code, 0);
    ASSERT_EQ(sessions.tryReconnect(sid, 11).error_code, 0);
    EXPECT_NE(sessions.tryReconnect(sid, 12).error_code, 0);
    EXPECT_EQ(sessions.getByConn(20)->player_id, 2);
}

TEST_F(ReconnectSession, BattleUnavailableFallsBackToLobbyAndClearsRoom) {
    auto sid = battle(); sessions.markDisconnected(10);
    ASSERT_EQ(sessions.tryReconnect(sid, 11).error_code, 0);
    EXPECT_TRUE(sessions.finishReconnect(sid, 2, false));
    auto* s = sessions.getBySession(sid);
    EXPECT_EQ(s->state, SessionState::IN_LOBBY);
    EXPECT_EQ(s->current_room, 0);
}

TEST_F(ReconnectSession, DuplicateLoginCannotReplaceBattleIdentity) {
    auto sid = battle();
    EXPECT_NE(sessions.login(11, "alice", "pass").error_code, 0);
    EXPECT_NE(sessions.login(10, "bob", "pass").error_code, 0);
    sessions.markDisconnected(10);
    EXPECT_NE(sessions.login(11, "alice", "pass").error_code, 0);
    EXPECT_EQ(sessions.getByPlayer(1)->session_id, sid);
}

TEST(WorkerReconnect, SnapshotPrecedesNewEpochTickAndOldCommandsAndCloseAreIgnored) {
    LogicWorker worker(0); Room room(7, 1);
    BattlePlayer p; p.id = 1;
    worker.addRoom(&room, {{1, p}});
    Command old{CommandType::MOVE, 1}; old.room_id = 7; old.sequence = 999; old.move_dir_x = -1;
    worker.pushCommand(old);
    worker.markDisconnected(1, 7, 1);
    std::promise<void> tick; auto ready = tick.get_future();
    bool restored = false, notified = false;
    uint64_t snapshot_tick = 0;
    worker.reconnect(1, 7, 2, [&](bool success, std::string data) {
        EXPECT_TRUE(success);
        BattleSnapshotNotify snap; EXPECT_TRUE(snap.ParseFromString(data));
        snapshot_tick = snap.current_tick(); restored = success;
        EXPECT_EQ(snap.players(0).position_x(), 0);
        // A delayed close stamped with old epoch must not freeze the new player.
        worker.markDisconnected(1, 7, 1);
        Command fresh{CommandType::MOVE, 1}; fresh.room_id = 7;
        fresh.sequence = 1; fresh.connection_epoch = 2; fresh.move_dir_x = 1;
        worker.pushCommand(fresh);
    });
    worker.setSendCallback([&](PlayerId, RoomId rid, uint64_t epoch, uint32_t message, const std::string& data) {
        if (message != 4004) return;
        EXPECT_TRUE(restored); EXPECT_EQ(rid, 7); EXPECT_EQ(epoch, 2);
        BattleStateNotify state; EXPECT_TRUE(state.ParseFromString(data));
        EXPECT_GT(state.tick(), snapshot_tick);
        EXPECT_FLOAT_EQ(state.players(0).position_x(), state.tick() * 10);
        if (!notified) { notified = true; tick.set_value(); }
    });
    worker.start(); auto status = ready.wait_for(2s); worker.stop();
    EXPECT_EQ(status, std::future_status::ready);
}

TEST(WorkerReconnect, RemovedRoomReportsFailureWithoutSnapshot) {
    LogicWorker worker(0); Room room(7, 1); BattlePlayer p; p.id = 1;
    worker.addRoom(&room, {{1, p}}); worker.markDisconnected(1, 7); worker.removeRoom(7);
    std::promise<bool> completed; auto ready = completed.get_future();
    worker.reconnect(1, 7, 2, [&](bool restored, std::string snapshot) {
        EXPECT_TRUE(snapshot.empty()); completed.set_value(restored);
    });
    worker.start(); auto status = ready.wait_for(2s); worker.stop();
    ASSERT_EQ(status, std::future_status::ready); EXPECT_FALSE(ready.get());
}

TEST_F(ReconnectSession, BattleEndWhileOfflinePreservesTransportState) {
    auto sid = battle(); sessions.markDisconnected(10);
    sessions.setState(sid, SessionState::IN_LOBBY);
    sessions.setCurrentRoom(sid, 0);
    EXPECT_EQ(sessions.getBySession(sid)->state, SessionState::DISCONNECTED);
    ASSERT_EQ(sessions.tryReconnect(sid, 11).error_code, 0);
    EXPECT_TRUE(sessions.finishReconnect(sid, 2, false));
    EXPECT_EQ(sessions.getBySession(sid)->state, SessionState::IN_LOBBY);
}

TEST_F(ReconnectSession, PasswordLoginCanReplaceExpiredBattleSession) {
    auto sid = battle(); sessions.markDisconnected(10); now += 30s;
    auto login = sessions.login(11, "alice", "pass");
    EXPECT_EQ(login.error_code, 0);
    EXPECT_NE(login.session_id, sid);
    EXPECT_EQ(sessions.getBySession(sid), nullptr);
}

TEST_F(ReconnectSession, LobbyAndWorkerDeliverAcknowledgementSnapshotThenNewTicks) {
    auto sid = battle();
    Room room(7, 1); room.addPlayer(1, "alice");
    LobbyExecutor lobby;
    BattleManager battles(1);
    std::vector<uint32_t> messages;
    std::promise<void> done; auto ready = done.get_future();
    bool requested = false, notified = false;
    battles.setSendCallback([&](PlayerId pid, RoomId rid, uint64_t epoch, uint32_t message, const std::string&) {
        lobby.post([&, pid, rid, epoch, message] {
            if (!requested) {
                requested = true;
                sessions.markDisconnected(10);
                battles.onPlayerDisconnect(1, 7, 1);
                EXPECT_EQ(sessions.tryReconnect(sid, 11).error_code, 0);
                battles.reconnect(1, 7, 2, [&](bool restored, std::string snapshot) {
                    lobby.post([&, restored, snapshot = std::move(snapshot)] {
                        EXPECT_TRUE(restored);
                        EXPECT_TRUE(sessions.finishReconnect(sid, 2, restored));
                        BattleSnapshotNotify parsed; EXPECT_TRUE(parsed.ParseFromString(snapshot));
                        messages.push_back(5002); messages.push_back(5003);
                        // Simulate an old-generation delivery delayed behind the barrier.
                        EXPECT_FALSE(sessions.acceptsBattleDelivery(1, 7, 1));
                    });
                });
            }
            if (sessions.acceptsBattleDelivery(pid, rid, epoch)) {
                messages.push_back(message);
                if (!notified) { notified = true; done.set_value(); }
            }
        });
    });
    battles.startBattle(&room, &sessions);
    lobby.start(1h, {}); battles.start();
    auto status = ready.wait_for(2s);
    battles.stop(); lobby.stop();
    ASSERT_EQ(status, std::future_status::ready);
    ASSERT_GE(messages.size(), 3);
    EXPECT_EQ(messages[0], 5002); EXPECT_EQ(messages[1], 5003); EXPECT_EQ(messages[2], 4004);
    EXPECT_EQ(sessions.getByConn(11)->state, SessionState::IN_BATTLE);
}
