#include <gtest/gtest.h>
#include <future>
#include "game/game_mode.h"
#include "game/tick_engine.h"
#include "game/logic_worker.h"
#include "game/room.h"
#include "messages.pb.h"
using namespace miniarena;
using namespace std::chrono_literals;
static std::unordered_map<PlayerId, BattlePlayer> party(int n = 2) {
    std::unordered_map<PlayerId, BattlePlayer> p;
    for (int i = 1; i <= n; ++i) { p[i].id = i; }
    return p;
}
static BattleResult result(CoopPveMode& mode, const std::unordered_map<PlayerId, BattlePlayer>& entities) {
    BattleResult r{std::string(32, 'a'), 1, 10, {}};
    for (const auto& [id, e] : entities) if (e.kind == EntityKind::Player)
        r.players.push_back({id, e.kills, e.deaths, e.damage_dealt, e.damage_taken, 1});
    mode.decorate(r, entities); return r;
}
TEST(CoopPve, ValidatesPartyAndSeparatesEntities) {
    for (int n = 2; n <= 4; ++n) {
        auto p = party(n); CoopPveMode mode; mode.initialize(p);
        EXPECT_EQ(p.size(), n * 2); EXPECT_EQ(mode.state().remaining_enemies, n);
        for (const auto& [id, e] : p) {
            EXPECT_EQ(e.id, id); EXPECT_EQ(e.team_id, id < kFirstNpcId ? 1 : 2);
            EXPECT_EQ(e.kind, id < kFirstNpcId ? EntityKind::Player : EntityKind::Monster);
        }
    }
    CoopPveMode mode; auto one = party(1), five = party(5);
    EXPECT_THROW(mode.initialize(one), std::invalid_argument);
    EXPECT_THROW(mode.initialize(five), std::invalid_argument);
    EXPECT_THROW(Room(1, 1, ModeId::CoopPve), std::invalid_argument);
    auto bad = party(); bad[1].id = kFirstNpcId;
    EXPECT_THROW(mode.initialize(bad), std::invalid_argument);
}
TEST(CoopPve, AiUsesNearestLiveHumanAndSharedCooldown) {
    auto p = party(); CoopPveMode mode; mode.initialize(p); TickEngine engine;
    for (auto& [id, e] : p) { e.pos_x = 0; e.pos_y = 0; }
    auto commands = mode.serverCommands(p);
    ASSERT_EQ(commands.size(), 4);
    EXPECT_EQ(commands[1].target_id, 1); EXPECT_EQ(commands[3].target_id, 1);
    engine.processTick(p, commands, nullptr, nullptr);
    EXPECT_LT(p[1].hp, 1000); const int hp = p[1].hp;
    engine.processTick(p, mode.serverCommands(p), nullptr, nullptr);
    EXPECT_EQ(p[1].hp, hp);
    p[1].alive = false;
    EXPECT_EQ(mode.serverCommands(p)[1].target_id, 2);
    p[2].pos_x = 200;
    EXPECT_EQ(mode.serverCommands(p)[0].type, CommandType::MOVE);
}
TEST(CoopPve, RealCombatClearsThreeWavesAndCreditsDeadTeammate) {
    auto p = party(); CoopPveMode mode; mode.initialize(p); TickEngine engine;
    p[1].atk = 10000; p[2].alive = false; p[2].hp = 0; p[2].deaths = 1;
    uint64_t seq = 0; bool finished = false;
    for (uint64_t tick = 1; tick <= 100 && !finished; ++tick) {
        std::vector<Command> cmds;
        for (const auto& [id, e] : p) if (e.kind != EntityKind::Player && e.alive) {
            p[1].pos_x = e.pos_x; p[1].pos_y = e.pos_y;
            Command c{CommandType::ATTACK, 1}; c.sequence = ++seq; c.target_id = id;
            cmds.push_back(c); break;
        }
        auto ai = mode.serverCommands(p); cmds.insert(cmds.end(), ai.begin(), ai.end());
        mode.beforeTick(p, {}); engine.processTick(p, cmds, nullptr, nullptr);
        finished = mode.afterTick(p, tick, 100);
    }
    ASSERT_TRUE(finished); EXPECT_EQ(mode.state().finish_reason, 4);
    EXPECT_EQ(mode.state().wave, 3); EXPECT_FALSE(mode.state().boss_alive);
    EXPECT_EQ(p[1].kills, 6); EXPECT_FALSE(p[2].alive); EXPECT_EQ(p.size(), 8);
    auto r = result(mode, p); ASSERT_TRUE(validResult(r));
    for (auto& e : r.players) EXPECT_TRUE(e.won);
    EXPECT_EQ(r.team1_score, 6); EXPECT_EQ(r.team2_score, 1);
    EXPECT_TRUE(mode.afterTick(p, 101, 100)); EXPECT_EQ(p.size(), 8);
}
TEST(CoopPve, WipeTimeoutAndAbortHaveDistinctOutcomes) {
    for (int reason : {2, 3, 5}) {
        auto p = party(); CoopPveMode mode; mode.initialize(p);
        if (reason == 5) for (auto& [id, e] : p) if (e.kind == EntityKind::Player) { e.alive = false; e.hp = 0; e.deaths = 1; }
        if (reason != 3) EXPECT_TRUE(mode.afterTick(p, 10, 10));
        auto r = result(mode, p); EXPECT_TRUE(validResult(r)); EXPECT_EQ(r.finish_reason, reason);
        EXPECT_EQ(r.winner_team, reason == 3 ? 0 : 2);
        for (auto& e : r.players) EXPECT_FALSE(e.won);
        r.players[0].player_id = kFirstNpcId; EXPECT_FALSE(validResult(r));
    }
}
TEST(CoopPve, FinalClearWinsAtDeadlineButSimultaneousWipeLoses) {
    for (bool wipe : {false, true}) {
        auto p = party(); CoopPveMode mode; mode.initialize(p);
        for (int wave = 1; wave <= 3; ++wave) {
            for (auto& [id, e] : p) if (e.kind != EntityKind::Player) { e.alive = false; e.hp = 0; }
            if (wipe && wave == 3) for (auto& [id, e] : p) e.alive = false;
            EXPECT_EQ(mode.afterTick(p, wave, 3), wave == 3);
        }
        EXPECT_EQ(mode.state().finish_reason, wipe ? 5 : 4);
    }
}
TEST(CoopPve, WorkerRejectsForgedNpcCommandsAndSettlesOnlyHumans) {
    LogicWorker worker(0); Room room(7, 2, ModeId::CoopPve);
    worker.addRoom(&room, party(), std::string(32, 'a'), 2);
    Command forged{CommandType::LEAVE, kFirstNpcId}; forged.room_id = 7; forged.sequence = 1;
    worker.pushCommand(forged);
    int states = 0;
    worker.setSendCallback([&](PlayerId recipient, RoomId, uint64_t, uint32_t msg, const std::string& data) {
        EXPECT_LT(recipient, kFirstNpcId);
        if (msg != 4004) return;
        ++states; BattleStateNotify state; ASSERT_TRUE(state.ParseFromString(data));
        EXPECT_EQ(state.mode(), 2); EXPECT_EQ(state.wave(), 1); EXPECT_EQ(state.remaining_enemies(), 2);
        BattleSnapshotNotify snap; ASSERT_TRUE(snap.ParseFromString(worker.getSnapshot(7)));
        EXPECT_EQ(snap.players_size(), 4); EXPECT_EQ(snap.wave(), 1);
        for (const auto& e : snap.players()) {
            EXPECT_EQ(e.player_id(), e.entity_kind() == 0 ? e.entity_id() : 0);
            if (e.entity_kind() != 0) EXPECT_TRUE(e.alive());
        }
    });
    std::promise<BattleResult> done; auto ready = done.get_future();
    worker.setFinishCallback([&](BattleResult r) { done.set_value(std::move(r)); });
    worker.start(); auto status = ready.wait_for(2s); worker.stop();
    ASSERT_EQ(status, std::future_status::ready); auto r = ready.get();
    EXPECT_TRUE(validResult(r)); EXPECT_EQ(r.players.size(), 2); EXPECT_EQ(r.finish_reason, 2); EXPECT_EQ(states, 4);
}

TEST(CoopPve, ReconnectPreservesWaveAndNpcIdentity) {
    LogicWorker worker(0); Room room(7, 2, ModeId::CoopPve);
    worker.addRoom(&room, party(), std::string(32, 'a'), 100);
    worker.markDisconnected(1, 7, 1);
    std::promise<std::string> done; auto ready = done.get_future();
    worker.reconnect(1, 7, 2, [&](bool ok, std::string data) { EXPECT_TRUE(ok); done.set_value(std::move(data)); });
    worker.start(); auto status = ready.wait_for(2s); worker.stop();
    ASSERT_EQ(status, std::future_status::ready);
    BattleSnapshotNotify snap; ASSERT_TRUE(snap.ParseFromString(ready.get()));
    EXPECT_EQ(snap.mode(), 2); EXPECT_EQ(snap.wave(), 1); EXPECT_EQ(snap.remaining_enemies(), 2);
    std::unordered_set<uint64_t> ids;
    for (const auto& e : snap.players()) ids.insert(e.entity_id());
    EXPECT_EQ(ids, (std::unordered_set<uint64_t>{1, 2, kFirstNpcId, kFirstNpcId + 1}));
}
TEST(CoopPve, BossUsesSkillThenBasicAttackAndNpcDeathHasEntityIdentity) {
    auto p = party(); CoopPveMode mode; mode.initialize(p); TickEngine engine;
    for (int wave = 1; wave <= 2; ++wave) {
        for (auto& [id, e] : p) if (e.kind != EntityKind::Player) e.alive = false;
        mode.afterTick(p, wave, 100);
    }
    PlayerId boss = 0;
    for (auto& [id, e] : p) { e.pos_x = e.pos_y = 0; if (e.kind == EntityKind::Boss) boss = id; }
    auto cmds = mode.serverCommands(p); ASSERT_EQ(cmds.size(), 2);
    EXPECT_EQ(cmds[1].type, CommandType::SKILL);
    engine.processTick(p, cmds, nullptr, nullptr);
    EXPECT_GT(p.at(boss).cooldowns.at(1), 0);
    EXPECT_EQ(mode.serverCommands(p)[1].type, CommandType::ATTACK);
    p[1].atk = 10000; Command attack{CommandType::ATTACK, 1}; attack.sequence = 1; attack.target_id = boss;
    Broadcaster bc; int deaths = 0;
    bc.setSendCallback([&](PlayerId, uint32_t message, const std::string& data) {
        if (message != 4005) return;
        PlayerDeathNotify notice; ASSERT_TRUE(notice.ParseFromString(data)); ++deaths;
        EXPECT_EQ(notice.player_id(), 0); EXPECT_EQ(notice.entity_id(), boss);
        EXPECT_EQ(notice.entity_kind(), 2); EXPECT_EQ(notice.killer_id(), 1); EXPECT_EQ(notice.killer_entity_id(), 1);
    });
    engine.processTick(p, {attack}, &bc, nullptr); EXPECT_EQ(deaths, 1);
}
