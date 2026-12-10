#include <gtest/gtest.h>
#include <limits>
#include <cmath>
#include "game/tick_engine.h"
#include "game/broadcaster.h"
#include "game/aoi_grid.h"

using namespace miniarena;

class TickEngineTest : public ::testing::Test {
protected:
    void SetUp() override {
        // Setup two players
        BattlePlayer p1;
        p1.id = 1; p1.username = "alice";
        p1.pos_x = 0; p1.pos_y = 0;
        players_[1] = p1;

        BattlePlayer p2;
        p2.id = 2; p2.username = "bob";
        p2.pos_x = 50; p2.pos_y = 0;
        players_[2] = p2;

        bc_.setSendCallback([](PlayerId, uint32_t, const std::string&) {});
    }

    std::unordered_map<PlayerId, BattlePlayer> players_;
    TickEngine engine_;
    Broadcaster bc_;
    AoiGrid aoi_;
};

TEST_F(TickEngineTest, MoveChangesPosition) {
    Command cmd;
    cmd.type = CommandType::MOVE;
    cmd.player_id = 1;
    cmd.sequence = 1;
    cmd.move_dir_x = 1.0f;
    cmd.move_dir_y = 0.0f;

    float old_x = players_[1].pos_x;
    engine_.processTick(players_, {cmd}, &bc_, &aoi_);

    // 200 px/s * 0.05s = 10 pixels
    EXPECT_GT(players_[1].pos_x, old_x);
    EXPECT_FLOAT_EQ(players_[1].dir_x, 1.0f);
    EXPECT_FLOAT_EQ(players_[1].dir_y, 0.0f);
}

TEST_F(TickEngineTest, StopMoveZeroesDirection) {
    players_[1].dir_x = 0.5f;
    players_[1].dir_y = 0.5f;

    Command cmd;
    cmd.type = CommandType::STOP_MOVE;
    cmd.player_id = 1;
    cmd.sequence = 1;

    engine_.processTick(players_, {cmd}, &bc_, &aoi_);
    EXPECT_FLOAT_EQ(players_[1].dir_x, 0.0f);
    EXPECT_FLOAT_EQ(players_[1].dir_y, 0.0f);
}

TEST_F(TickEngineTest, AttackReducesHp) {
    Command cmd;
    cmd.type = CommandType::ATTACK;
    cmd.player_id = 1;
    cmd.target_id = 2;
    cmd.sequence = 1;

    int32_t old_hp = players_[2].hp;
    engine_.processTick(players_, {cmd}, &bc_, &aoi_);

    EXPECT_LT(players_[2].hp, old_hp);
    EXPECT_GT(players_[1].damage_dealt, 0);
    EXPECT_EQ(players_[2].damage_taken, players_[1].damage_dealt);
}

TEST_F(TickEngineTest, AttackKillsTarget) {
    players_[2].hp = 1;  // Almost dead
    players_[1].atk = 10000;  // Overkill

    Command cmd;
    cmd.type = CommandType::ATTACK;
    cmd.player_id = 1;
    cmd.target_id = 2;
    cmd.sequence = 1;

    engine_.processTick(players_, {cmd}, &bc_, &aoi_);
    EXPECT_FALSE(players_[2].alive);
    EXPECT_EQ(players_[2].hp, 0);
    EXPECT_EQ(players_[1].kills, 1);
    EXPECT_EQ(players_[2].deaths, 1);
}

TEST_F(TickEngineTest, SkillOnCooldownIgnored) {
    Command cmd;
    cmd.type = CommandType::SKILL;
    cmd.player_id = 1;
    cmd.target_id = 2;
    cmd.skill_id = 1;
    cmd.sequence = 1;

    // First use sets cooldown
    engine_.processTick(players_, {cmd}, &bc_, &aoi_);
    int32_t hp_after_first = players_[2].hp;

    // Second use should be ignored (3000ms cooldown)
    cmd.sequence = 2;
    engine_.processTick(players_, {cmd}, &bc_, &aoi_);
    EXPECT_EQ(players_[2].hp, hp_after_first);
}

TEST_F(TickEngineTest, SequenceDedup) {
    Command cmd;
    cmd.type = CommandType::MOVE;
    cmd.player_id = 1;
    cmd.sequence = 42;
    cmd.move_dir_x = 1.0f;
    cmd.move_dir_y = 0.0f;

    engine_.processTick(players_, {cmd}, &bc_, &aoi_);
    float pos_after_first = players_[1].pos_x;

    // Stale stop must not replace the current movement intent.
    cmd.type = CommandType::STOP_MOVE;
    // Same sequence again → should be ignored
    engine_.processTick(players_, {cmd}, &bc_, &aoi_);
    EXPECT_FLOAT_EQ(players_[1].pos_x, pos_after_first + 10);

    // Older sequence → also ignored
    cmd.sequence = 41;
    engine_.processTick(players_, {cmd}, &bc_, &aoi_);
    EXPECT_FLOAT_EQ(players_[1].pos_x, pos_after_first + 20);
}

TEST_F(TickEngineTest, DeadPlayerCannotAct) {
    players_[1].alive = false;

    Command cmd;
    cmd.type = CommandType::ATTACK;
    cmd.player_id = 1;
    cmd.target_id = 2;
    cmd.sequence = 1;

    int32_t old_hp = players_[2].hp;
    engine_.processTick(players_, {cmd}, &bc_, &aoi_);
    EXPECT_EQ(players_[2].hp, old_hp);
}

TEST_F(TickEngineTest, CooldownDecreasesOverTicks) {
    Command cmd;
    cmd.type = CommandType::SKILL;
    cmd.player_id = 1;
    cmd.skill_id = 1;
    cmd.target_id = 2;
    cmd.sequence = 1;

    engine_.processTick(players_, {cmd}, &bc_, &aoi_);
    EXPECT_TRUE(players_[1].cooldowns.count(1) > 0);

    // Run many ticks to clear cooldown
    for (int i = 0; i < 80; ++i) {  // 80 * 50ms = 4000ms > 3000ms cooldown
        engine_.processTick(players_, {}, &bc_, &aoi_);
    }
    EXPECT_EQ(players_[1].cooldowns.count(1), 0);
}

TEST_F(TickEngineTest, MovementIndependentOfPacketRateAndPersistsWithoutPackets) {
    auto baseline = players_;
    TickEngine other;
    uint64_t sequence = 0;
    for (int tick = 0; tick < 20; ++tick) {
        Command move{CommandType::MOVE, 1};
        move.move_dir_x = 1;
        move.sequence = tick + 1;
        other.processTick(baseline, {move}, nullptr, nullptr);
        std::vector<Command> spam;
        for (int i = 0; i < 100; ++i) { move.sequence = ++sequence; spam.push_back(move); }
        engine_.processTick(players_, spam, nullptr, nullptr);
    }
    EXPECT_FLOAT_EQ(players_[1].pos_x, 200);
    EXPECT_FLOAT_EQ(players_[1].pos_x, baseline[1].pos_x);
    engine_.processTick(players_, {}, nullptr, nullptr);
    EXPECT_FLOAT_EQ(players_[1].pos_x, 210);
}

TEST_F(TickEngineTest, LastIntentWinsAndZeroDirectionStops) {
    Command move{CommandType::MOVE, 1};
    move.sequence = 1; move.move_dir_x = 1;
    Command stop{CommandType::STOP_MOVE, 1}; stop.sequence = 2;
    engine_.processTick(players_, {move, stop}, nullptr, nullptr);
    EXPECT_FLOAT_EQ(players_[1].pos_x, 0);
    move.sequence = 3;
    engine_.processTick(players_, {move}, nullptr, nullptr);
    move.sequence = 4; move.move_dir_x = 0;
    engine_.processTick(players_, {move}, nullptr, nullptr);
    engine_.processTick(players_, {}, nullptr, nullptr);
    EXPECT_FLOAT_EQ(players_[1].pos_x, 10);
}

TEST_F(TickEngineTest, InvalidFloatDoesNotPoisonStateOrSequence) {
    Command invalid{CommandType::MOVE, 1};
    invalid.sequence = 999;
    invalid.move_dir_x = std::numeric_limits<float>::quiet_NaN();
    engine_.processTick(players_, {invalid}, nullptr, &aoi_);
    invalid.move_dir_x = std::numeric_limits<float>::infinity();
    engine_.processTick(players_, {invalid}, nullptr, &aoi_);
    invalid.sequence = 1;
    invalid.move_dir_x = std::numeric_limits<float>::max();
    invalid.move_dir_y = std::numeric_limits<float>::max();
    engine_.processTick(players_, {invalid}, nullptr, &aoi_);
    EXPECT_TRUE(std::isfinite(players_[1].pos_x));
    EXPECT_NEAR(std::hypot(players_[1].pos_x, players_[1].pos_y), 10, 0.001);
}

TEST_F(TickEngineTest, AttackSpamRespectsFixedCooldown) {
    Command attack{CommandType::ATTACK, 1}; attack.target_id = 2;
    std::vector<Command> spam;
    for (int i = 1; i <= 100; ++i) { attack.sequence = i; spam.push_back(attack); }
    engine_.processTick(players_, spam, nullptr, nullptr);
    EXPECT_EQ(players_[2].hp, 925);
    for (int i = 1; i < 10; ++i) {
        attack.sequence = 100 + i;
        engine_.processTick(players_, {attack}, nullptr, nullptr);
        EXPECT_EQ(players_[2].hp, 925);
    }
    attack.sequence = 110;
    engine_.processTick(players_, {attack}, nullptr, nullptr);
    EXPECT_EQ(players_[2].hp, 850);
}

TEST_F(TickEngineTest, SelfAttackAndOutOfRangeSkillAreRejected) {
    Command attack{CommandType::ATTACK, 1}; attack.sequence = 1; attack.target_id = 1;
    engine_.processTick(players_, {attack}, nullptr, nullptr);
    EXPECT_EQ(players_[1].hp, 1000);
    Command skill{CommandType::SKILL, 1}; skill.sequence = 2; skill.target_id = 2; skill.skill_id = 2;
    players_[2].pos_x = 1000;
    engine_.processTick(players_, {skill}, nullptr, nullptr);
    EXPECT_EQ(players_[2].hp, 1000);
    EXPECT_TRUE(players_[1].cooldowns.empty());
}

TEST_F(TickEngineTest, WorldBoundaryKeepsAoiCoordinatesBounded) {
    players_[1].pos_x = TickEngine::kWorldLimit - 1;
    Command move{CommandType::MOVE, 1}; move.sequence = 1; move.move_dir_x = 1;
    engine_.processTick(players_, {move}, nullptr, &aoi_);
    EXPECT_FLOAT_EQ(players_[1].pos_x, TickEngine::kWorldLimit);
}

TEST_F(TickEngineTest, EngineDoesNotEmitDuplicatePlaceholderState) {
    int states = 0;
    bc_.setSendCallback([&](PlayerId, uint32_t message, const std::string&) {
        if (message == 4004) ++states;
    });
    engine_.processTick(players_, {}, &bc_, &aoi_);
    bc_.flushOverrides();
    EXPECT_EQ(states, 0);
}

TEST_F(TickEngineTest, InvalidSkillCoordinatesDoNotConsumeSequenceOrCooldown) {
    Command skill{CommandType::SKILL, 1}; skill.target_id = 2; skill.skill_id = 1;
    skill.sequence = 999; skill.skill_target_x = std::numeric_limits<float>::infinity();
    engine_.processTick(players_, {skill}, nullptr, nullptr);
    EXPECT_EQ(players_[2].hp, 1000);
    EXPECT_TRUE(players_[1].cooldowns.empty());
    skill.sequence = 1; skill.skill_target_x = 0;
    engine_.processTick(players_, {skill}, nullptr, nullptr);
    EXPECT_LT(players_[2].hp, 1000);
}

TEST(TickWatermark, TracksConsideredInputsAndResetsForReconnect) {
    miniarena::TickEngine engine;
    std::unordered_map<miniarena::PlayerId, miniarena::BattlePlayer> players;
    players[1].id = 1;
    miniarena::Command move{miniarena::CommandType::MOVE, 1}; move.sequence = 7; move.move_dir_x = 1;
    engine.processTick(players, {move}, nullptr, nullptr);
    EXPECT_EQ(engine.lastSequence(1), 7);
    move.sequence = 6; engine.processTick(players, {move}, nullptr, nullptr);
    EXPECT_EQ(engine.lastSequence(1), 7);
    move.sequence = 8; move.move_dir_x = std::numeric_limits<float>::infinity();
    engine.processTick(players, {move}, nullptr, nullptr); EXPECT_EQ(engine.lastSequence(1), 7);
    engine.resetSequence(1); EXPECT_EQ(engine.lastSequence(1), 0);
}
