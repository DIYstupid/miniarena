#include <gtest/gtest.h>
#include <future>
#include "game/logic_worker.h"
#include "game/battle_manager.h"
#include "game/lobby_executor.h"
#include "game/session_manager.h"
#include "messages.pb.h"
using namespace miniarena;
using namespace std::chrono_literals;

TEST(Settlement, TimedFinishCapturesActualDamageKillsAndTicks) {
    LogicWorker worker(0); Room room(7, 2);
    BattlePlayer attacker; attacker.id = 1; attacker.atk = 10000;
    BattlePlayer victim; victim.id = 2; victim.hp = 7;
    worker.addRoom(&room, {{1, attacker}, {2, victim}}, std::string(32, 'a'), 2);
    Command attack{CommandType::ATTACK, 1}; attack.room_id = 7; attack.target_id = 2; attack.sequence = 1;
    worker.pushCommand(attack);
    std::promise<BattleResult> completed; auto ready = completed.get_future();
    worker.setFinishCallback([&](BattleResult result) { completed.set_value(std::move(result)); });
    worker.start(); auto status = ready.wait_for(2s); worker.stop();
    ASSERT_EQ(status, std::future_status::ready);
    auto result = ready.get(); ASSERT_TRUE(validResult(result));
    EXPECT_EQ(result.ticks, 2); ASSERT_EQ(result.players.size(), 2);
    EXPECT_EQ(result.players[0].player_id, 1); EXPECT_EQ(result.players[0].kills, 1);
    EXPECT_EQ(result.players[0].damage_dealt, 7); EXPECT_EQ(result.players[0].rank, 1);
    EXPECT_EQ(result.players[1].damage_taken, 7); EXPECT_EQ(result.players[1].deaths, 1);
    EXPECT_EQ(result.players[1].rank, 2);
}

TEST(Settlement, ManualFinishFreezesOnceAndRejectsReconnect) {
    LogicWorker worker(0); Room room(7, 1); BattlePlayer p; p.id = 1;
    worker.addRoom(&room, {{1, p}}, std::string(32, 'b'), 100);
    worker.finishRoom(7); worker.finishRoom(7);
    worker.markDisconnected(1, 7);
    int completed = 0; int sent = 0;
    worker.setFinishCallback([&](BattleResult result) { ++completed; EXPECT_EQ(result.ticks, 0); });
    worker.setSendCallback([&](PlayerId, RoomId, uint64_t, uint32_t, const std::string&) { ++sent; });
    std::promise<bool> barrier; auto ready = barrier.get_future();
    worker.reconnect(1, 7, 2, [&](bool restored, std::string) { barrier.set_value(restored); });
    worker.start(); auto status = ready.wait_for(2s); worker.stop();
    ASSERT_EQ(status, std::future_status::ready); EXPECT_FALSE(ready.get());
    EXPECT_EQ(completed, 1); EXPECT_EQ(sent, 0);
}

TEST(Settlement, EqualScoresShareRankWithStablePlayerOrder) {
    LogicWorker worker(0); Room room(7, 2); BattlePlayer a, b; a.id = 9; b.id = 2;
    worker.addRoom(&room, {{9, a}, {2, b}}, std::string(32, 'c'), 1);
    std::promise<BattleResult> completed; auto ready = completed.get_future();
    worker.setFinishCallback([&](BattleResult result) { completed.set_value(std::move(result)); });
    worker.start(); auto status = ready.wait_for(2s); worker.stop();
    ASSERT_EQ(status, std::future_status::ready); auto result = ready.get();
    EXPECT_EQ(result.players[0].player_id, 2); EXPECT_EQ(result.players[1].player_id, 9);
    EXPECT_EQ(result.players[0].rank, 1); EXPECT_EQ(result.players[1].rank, 1);
}

TEST(Settlement, FailedOrAmbiguousStoreRetainsSameResultUntilSuccessfulRetry) {
    SessionManager sessions(nullptr, nullptr, [](const std::string& name, const std::string&) {
        PlayerRecord p; p.id = 1; p.username = name; p.password_hash = "pw"; return std::optional{p};
    });
    auto login = sessions.login(1, "alice", "pw"); ASSERT_EQ(login.error_code, 0);
    Room room(7, 1); room.addPlayer(1, "alice");
    LobbyExecutor lobby; BattleManager manager(1, 1);
    std::promise<void> done; auto ready = done.get_future();
    int attempts = 0, frozen = 0, committed = 0;
    std::string id, payload;
    manager.setSettlementCallbacks(
        [&](std::function<void()> f) { return lobby.post(std::move(f)); },
        [&](const BattleResult& r) {
            EXPECT_TRUE(validResult(r));
            ++attempts;
            if (attempts == 1) {
                id = r.match_id; payload = canonicalResult(r);
                EXPECT_EQ(manager.activeBattles(), 1); EXPECT_EQ(manager.pendingSettlements(), 1);
                return SaveResult::RetryableFailure; // Includes commit succeeded but ack was lost.
            }
            EXPECT_EQ(r.match_id, id); EXPECT_EQ(canonicalResult(r), payload);
            return SaveResult::AlreadyStored;
        },
        [&](const BattleResult&) { ++frozen; },
        [&](const BattleResult&) { ++committed; done.set_value(); });
    manager.startBattle(&room, &sessions);
    lobby.start(10ms, [&] { manager.retrySettlements(); }); manager.start();
    auto status = ready.wait_for(3s); manager.stop(); lobby.stop();
    ASSERT_EQ(status, std::future_status::ready);
    EXPECT_EQ(frozen, 1); EXPECT_EQ(committed, 1); EXPECT_EQ(attempts, 2);
    EXPECT_EQ(manager.activeBattles(), 0); EXPECT_EQ(manager.pendingSettlements(), 0);
    EXPECT_EQ(id.size(), 32);
}

TEST(Settlement, InvalidResultsAreRejectedBeforeStorage) {
    BattleResult r{std::string(32, 'd'), 1, 20, {{1, 0, 0, 0, 0, 1}}};
    EXPECT_TRUE(validResult(r));
    r.players.push_back(r.players.front()); EXPECT_FALSE(validResult(r));
    r.players.pop_back(); r.match_id = "unsafe'"; EXPECT_FALSE(validResult(r));
}

TEST(Settlement, ConflictingResultStaysPendingWithoutFalseSuccess) {
    SessionManager sessions(nullptr, nullptr, [](const std::string&, const std::string&) {
        PlayerRecord p; p.id = 1; p.password_hash = "pw"; return std::optional{p};
    });
    auto login = sessions.login(1, "alice", "pw"); ASSERT_EQ(login.error_code, 0);
    Room room(7, 1); room.addPlayer(1, "alice");
    LobbyExecutor lobby; BattleManager manager(1, 1);
    std::promise<void> attempted; auto ready = attempted.get_future(); int calls = 0, notified = 0;
    manager.setSettlementCallbacks(
        [&](std::function<void()> f) { return lobby.post(std::move(f)); },
        [&](const BattleResult&) { ++calls; attempted.set_value(); return SaveResult::Conflict; },
        [](const BattleResult&) {}, [&](const BattleResult&) { ++notified; });
    manager.startBattle(&room, &sessions); lobby.start(1h, {}); manager.start();
    auto status = ready.wait_for(2s); manager.stop(); lobby.stop();
    ASSERT_EQ(status, std::future_status::ready);
    manager.retrySettlements(); manager.endBattle(7);
    EXPECT_EQ(calls, 1); EXPECT_EQ(notified, 0); EXPECT_EQ(manager.pendingSettlements(), 1);
    EXPECT_EQ(manager.activeBattles(), 1);
}

TEST(Settlement, ReconnectDuringPendingSettlementKeepsRoomUntilCommit) {
    SessionManager sessions(nullptr, nullptr, [](const std::string&, const std::string&) {
        PlayerRecord p; p.id = 1; p.password_hash = "pw"; return std::optional{p};
    });
    auto login = sessions.login(1, "alice", "pw"); ASSERT_EQ(login.error_code, 0);
    sessions.setCurrentRoom(login.session_id, 7);
    sessions.setState(login.session_id, SessionState::SETTLEMENT);
    sessions.markDisconnected(1);
    ASSERT_EQ(sessions.tryReconnect(login.session_id, 2).error_code, 0);
    ASSERT_TRUE(sessions.finishReconnect(login.session_id, 2, true));
    EXPECT_EQ(sessions.getByConn(2)->state, SessionState::SETTLEMENT);
    EXPECT_EQ(sessions.getByConn(2)->current_room, 7);
}

TEST(Settlement, EndingWhileReconnectIsPendingDoesNotRestoreBattle) {
    SessionManager sessions(nullptr, nullptr, [](const std::string&, const std::string&) {
        PlayerRecord p; p.id = 1; p.password_hash = "pw"; return std::optional{p};
    });
    auto login = sessions.login(1, "alice", "pw"); ASSERT_EQ(login.error_code, 0);
    sessions.setCurrentRoom(login.session_id, 7); sessions.setState(login.session_id, SessionState::IN_BATTLE);
    sessions.markDisconnected(1); ASSERT_EQ(sessions.tryReconnect(login.session_id, 2).error_code, 0);
    sessions.setState(login.session_id, SessionState::SETTLEMENT);
    ASSERT_TRUE(sessions.finishReconnect(login.session_id, 2, true));
    EXPECT_EQ(sessions.getByConn(2)->state, SessionState::SETTLEMENT);
    EXPECT_FALSE(sessions.acceptsBattleDelivery(1, 7, 2));
    EXPECT_NE(sessions.login(3, "alice", "pw").error_code, 0);
}
