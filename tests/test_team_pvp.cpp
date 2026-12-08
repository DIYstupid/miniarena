#include <gtest/gtest.h>
#include <deque>
#include <future>
#include "game/game_mode.h"
#include "game/tick_engine.h"
#include "game/logic_worker.h"
#include "game/match_manager.h"
#include "game/room_manager.h"
#include "game/session_manager.h"
#include "messages.pb.h"
using namespace miniarena;
using namespace std::chrono_literals;

static std::unordered_map<PlayerId, BattlePlayer> fourPlayers() {
    std::unordered_map<PlayerId, BattlePlayer> players;
    for (PlayerId id = 1; id <= 4; ++id) { BattlePlayer p; p.id = id; players[id] = p; }
    return players;
}
TEST(TeamPvp, StableTwoTeamsAndSymmetricSpawns) {
    auto players = fourPlayers(); TeamPvpMode mode; mode.initialize(players);
    EXPECT_EQ(players[1].team_id, 1); EXPECT_EQ(players[3].team_id, 1);
    EXPECT_EQ(players[2].team_id, 2); EXPECT_EQ(players[4].team_id, 2);
    EXPECT_FLOAT_EQ(players[1].pos_x, -players[2].pos_x);
    EXPECT_NE(players[1].pos_y, players[3].pos_y);
    players.erase(4); EXPECT_THROW(mode.initialize(players), std::invalid_argument);
    EXPECT_THROW(Room(1, 3, ModeId::TeamPvp), std::invalid_argument);
}
TEST(TeamPvp, AttackAndEverySkillRejectFriendlyFireWithoutCooldown) {
    auto players = fourPlayers(); TeamPvpMode mode; mode.initialize(players); TickEngine engine;
    players[1].pos_x = players[3].pos_x = 0; players[1].pos_y = players[3].pos_y = 0;
    Command attack{CommandType::ATTACK, 1}; attack.target_id = 3; attack.sequence = 1;
    engine.processTick(players, {attack}, nullptr, nullptr);
    for (int skill = 1; skill <= 3; ++skill) {
        Command cmd{CommandType::SKILL, 1}; cmd.target_id = 3; cmd.sequence = skill + 1; cmd.skill_id = skill;
        engine.processTick(players, {cmd}, nullptr, nullptr);
    }
    EXPECT_EQ(players[3].hp, 1000); EXPECT_EQ(players[1].attack_cooldown_ms, 0);
    EXPECT_TRUE(players[1].cooldowns.empty()); EXPECT_EQ(players[1].damage_dealt, 0);
}
TEST(TeamPvp, EnemyDeathScoresOnceAndRespawnsAfterExactlySixtyTicks) {
    auto players = fourPlayers(); TeamPvpMode mode; mode.initialize(players); TickEngine engine;
    players[1].pos_x = players[2].pos_x = 0; players[1].pos_y = players[2].pos_y = 0;
    players[2].hp = 7;
    Command attack{CommandType::ATTACK, 1}; attack.target_id = 2; attack.sequence = 1;
    engine.processTick(players, {attack}, nullptr, nullptr);
    EXPECT_FALSE(mode.afterTick(players, 1, 1000)); EXPECT_EQ(mode.state().team1_score, 1);
    EXPECT_EQ(players[2].respawn_ticks, 60);
    for (int i = 0; i < 59; ++i) {
        mode.beforeTick(players, {}); engine.processTick(players, {}, nullptr, nullptr);
        mode.afterTick(players, i + 2, 1000);
        EXPECT_FALSE(players[2].alive); EXPECT_EQ(mode.state().team1_score, 1);
    }
    mode.beforeTick(players, {});
    EXPECT_TRUE(players[2].alive); EXPECT_EQ(players[2].hp, 1000);
    EXPECT_FLOAT_EQ(players[2].pos_x, players[2].spawn_x); EXPECT_FALSE(players[2].moving);
    EXPECT_EQ(players[2].deaths, 1); EXPECT_EQ(players[1].kills, 1);
}
TEST(TeamPvp, DisconnectedDeadPlayerDoesNotRespawnUntilReconnected) {
    auto players = fourPlayers(); TeamPvpMode mode; mode.initialize(players);
    players[2].alive = false; players[2].hp = 0; mode.afterTick(players, 1, 1000);
    for (int i = 0; i < 100; ++i) mode.beforeTick(players, {2});
    EXPECT_FALSE(players[2].alive); EXPECT_EQ(players[2].respawn_ticks, 60);
    for (int i = 0; i < 60; ++i) mode.beforeTick(players, {});
    EXPECT_TRUE(players[2].alive);
}
TEST(TeamPvp, ScoreLimitWinsAndCreditsBothTeammates) {
    auto players = fourPlayers(); TeamPvpMode mode; mode.initialize(players);
    players[1].kills = 7; players[3].kills = 3;
    ASSERT_TRUE(mode.afterTick(players, 10, 1000)); EXPECT_EQ(mode.state().winner_team, 1);
    BattleResult result{std::string(32, 'a'), 7, 10, {}};
    for (const auto& [id, p] : players) result.players.push_back({id, p.kills, 0, 0, 0, 1});
    mode.decorate(result, players); ASSERT_TRUE(validResult(result));
    for (const auto& p : result.players) EXPECT_EQ(p.won, p.team_id == 1);
    EXPECT_EQ(result.finish_reason, 1);
}
TEST(TeamPvp, TimeoutAndDrawHaveExplicitResults) {
    auto players = fourPlayers(); TeamPvpMode mode; mode.initialize(players);
    players[2].kills = 1;
    EXPECT_FALSE(mode.afterTick(players, 9, 10)); EXPECT_TRUE(mode.afterTick(players, 10, 10));
    EXPECT_EQ(mode.state().winner_team, 2); EXPECT_EQ(mode.state().finish_reason, 2);
    TeamPvpMode draw; draw.initialize(players); players[1].kills = 1;
    EXPECT_TRUE(draw.afterTick(players, 10, 10)); EXPECT_EQ(draw.state().winner_team, 0);
}
TEST(TeamPvp, ManualAbortDoesNotInventWinner) {
    auto players = fourPlayers(); TeamPvpMode mode; mode.initialize(players);
    players[1].kills = 2; mode.afterTick(players, 1, 1000);
    BattleResult result{std::string(32, 'a'), 7, 1, {}};
    for (const auto& [id, p] : players) result.players.push_back({id, p.kills, 0, 0, 0, 1});
    mode.decorate(result, players); EXPECT_TRUE(validResult(result));
    EXPECT_EQ(result.finish_reason, 3); EXPECT_EQ(result.winner_team, 0);
    for (const auto& p : result.players) EXPECT_FALSE(p.won);
}
TEST(TeamPvp, WorkerPublishesModeAndTeamsInStateSnapshotAndFrozenResult) {
    LogicWorker worker(0); Room room(7, 4, ModeId::TeamPvp);
    worker.addRoom(&room, fourPlayers(), std::string(32, 'a'), 2);
    int states = 0;
    worker.setSendCallback([&](PlayerId recipient, RoomId, uint64_t, uint32_t msg, const std::string& data) {
        if (msg != 4004) return;
        BattleStateNotify state; ASSERT_TRUE(state.ParseFromString(data)); ++states;
        EXPECT_EQ(state.mode(), 1); EXPECT_EQ(state.remaining_ticks(), 2 - state.tick());
        for (const auto& p : state.players()) EXPECT_EQ(p.team_id(), p.player_id() % 2 ? 1 : 2);
        BattleSnapshotNotify snap; ASSERT_TRUE(snap.ParseFromString(worker.getSnapshot(7)));
        EXPECT_EQ(snap.mode(), 1); EXPECT_EQ(snap.players_size(), 4);
        EXPECT_EQ(snap.current_tick(), state.tick());
    });
    std::promise<BattleResult> done; auto ready = done.get_future();
    worker.setFinishCallback([&](BattleResult result) { done.set_value(std::move(result)); });
    worker.start(); auto status = ready.wait_for(2s); worker.stop();
    ASSERT_EQ(status, std::future_status::ready); auto result = ready.get();
    EXPECT_TRUE(validResult(result)); EXPECT_EQ(result.mode, 1); EXPECT_EQ(result.winner_team, 0);
    EXPECT_EQ(result.finish_reason, 2); EXPECT_EQ(states, 8);
}

class PvpMatch : public ::testing::Test {
protected:
    SessionManager sessions{nullptr, nullptr, [](const std::string& name, const std::string&) {
        PlayerRecord p; p.id = std::stoull(name); p.username = name; p.password_hash = "pw";
        return std::optional{p};
    }};
    RoomManager rooms;
    std::unordered_map<int, std::deque<PlayerId>> queue;
    MatchManager matcher{&rooms, &sessions, nullptr, 2, {
        [this](int mode, PlayerId id) { queue[mode].push_back(id); return true; },
        [this](int mode) -> std::optional<PlayerId> {
            if (queue[mode].empty()) return {}; auto id = queue[mode].front(); queue[mode].pop_front(); return id;
        }, [this](int mode) { return static_cast<int>(queue[mode].size()); }}};
    void login(int id) {
        auto result = sessions.login(id, std::to_string(id), "pw"); ASSERT_EQ(result.error_code, 0);
        sessions.setState(result.session_id, SessionState::IN_LOBBY);
    }
};
TEST_F(PvpMatch, RequiresFourUniqueEligiblePlayersAndKeepsPartialBatch) {
    for (int id = 1; id <= 5; ++id) login(id);
    matcher.joinQueue(1, 1); matcher.joinQueue(1, 1); matcher.joinQueue(2, 1); matcher.joinQueue(3, 1);
    queue[1].push_back(1); // stale duplicate from backend
    EXPECT_EQ(matcher.tryMatch(1), 0); EXPECT_EQ(rooms.roomCount(), 0);
    matcher.leaveQueue(2); matcher.joinQueue(4, 1);
    EXPECT_EQ(matcher.tryMatch(1), 0);
    matcher.joinQueue(5, 1); auto rid = matcher.tryMatch(1); ASSERT_NE(rid, 0);
    auto* room = rooms.getRoom(rid); EXPECT_EQ(room->mode(), ModeId::TeamPvp); EXPECT_EQ(room->playerCount(), 4);
    EXPECT_FALSE(room->hasPlayer(2));
    EXPECT_EQ(sessions.getByPlayer(2)->state, SessionState::IN_LOBBY);
}
TEST_F(PvpMatch, ModeQueuesAreIsolatedAndUnsupportedModesRejected) {
    for (int id = 1; id <= 4; ++id) login(id);
    EXPECT_NE(matcher.joinQueue(1, 99), 0);
    matcher.joinQueue(1, 0); matcher.joinQueue(2, 0); matcher.joinQueue(3, 1); matcher.joinQueue(4, 1);
    EXPECT_NE(matcher.tryMatch(0), 0); EXPECT_EQ(matcher.tryMatch(1), 0);
    EXPECT_EQ(sessions.getByPlayer(3)->state, SessionState::MATCHING);
}
TEST_F(PvpMatch, DisconnectedQueueEntriesCannotCreateUnderfilledRoom) {
    for (int id = 1; id <= 4; ++id) { login(id); matcher.joinQueue(id, 1); }
    sessions.markDisconnected(1);
    EXPECT_EQ(matcher.tryMatch(1), 0); EXPECT_EQ(rooms.roomCount(), 0);
    login(5); matcher.joinQueue(5, 1);
    EXPECT_NE(matcher.tryMatch(1), 0);
}

TEST_F(PvpMatch, PveFormsTwoToFourAndLeavesOneWaiting) {
    for (int id = 1; id <= 5; ++id) { login(id); EXPECT_EQ(matcher.joinQueue(id, 2), 0); }
    auto rid = matcher.tryMatch(2); ASSERT_NE(rid, 0);
    EXPECT_EQ(rooms.getRoom(rid)->mode(), ModeId::CoopPve); EXPECT_EQ(rooms.getRoom(rid)->playerCount(), 4);
    EXPECT_EQ(matcher.tryMatch(2), 0);
    login(6); matcher.joinQueue(6, 2); rid = matcher.tryMatch(2); ASSERT_NE(rid, 0);
    EXPECT_EQ(rooms.getRoom(rid)->playerCount(), 2);
    for (int id = 7; id <= 9; ++id) { login(id); matcher.joinQueue(id, 2); }
    rid = matcher.tryMatch(2); ASSERT_NE(rid, 0); EXPECT_EQ(rooms.getRoom(rid)->playerCount(), 3);
}
