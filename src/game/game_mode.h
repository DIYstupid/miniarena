#pragma once
#include <memory>
#include <unordered_map>
#include <unordered_set>
#include "battle_player.h"
#include "command.h"
#include "common/battle_result.h"

namespace miniarena {
enum class ModeId : int { Sandbox = 0, TeamPvp = 1, CoopPve = 2 };
struct ModeState {
    int team1_score = 0, team2_score = 0, winner_team = 0;
    int wave = 0, total_waves = 0, remaining_enemies = 0;
    bool boss_alive = false;
    bool finished = false;
    int finish_reason = 0; // 1 score limit, 2 time limit, 3 manual abort.
};
class GameMode {
public:
    virtual ~GameMode() = default;
    virtual void initialize(std::unordered_map<PlayerId, BattlePlayer>& players) = 0;
    virtual void beforeTick(std::unordered_map<PlayerId, BattlePlayer>& players,
                            const std::unordered_set<PlayerId>& disconnected) = 0;
    virtual bool afterTick(std::unordered_map<PlayerId, BattlePlayer>& players,
                           uint64_t tick, uint64_t max_ticks) = 0;
    virtual std::vector<Command> serverCommands(const std::unordered_map<PlayerId, BattlePlayer>&) { return {}; }
    virtual ModeState state() const = 0;
    virtual void decorate(BattleResult& result, const std::unordered_map<PlayerId, BattlePlayer>& players) const = 0;
};
class TeamPvpMode final : public GameMode {
public:
    static constexpr uint32_t kRespawnTicks = 60;
    explicit TeamPvpMode(int score_limit = 10) : score_limit_(score_limit) {}
    void initialize(std::unordered_map<PlayerId, BattlePlayer>& players) override;
    void beforeTick(std::unordered_map<PlayerId, BattlePlayer>& players,
                    const std::unordered_set<PlayerId>& disconnected) override;
    bool afterTick(std::unordered_map<PlayerId, BattlePlayer>& players,
                   uint64_t tick, uint64_t max_ticks) override;
    ModeState state() const override { return state_; }
    void decorate(BattleResult&, const std::unordered_map<PlayerId, BattlePlayer>&) const override;
private:
    int score_limit_;
    ModeState state_;
};
class CoopPveMode final : public GameMode {
public:
    void initialize(std::unordered_map<PlayerId, BattlePlayer>&) override;
    void beforeTick(std::unordered_map<PlayerId, BattlePlayer>&, const std::unordered_set<PlayerId>&) override {}
    std::vector<Command> serverCommands(const std::unordered_map<PlayerId, BattlePlayer>&) override;
    bool afterTick(std::unordered_map<PlayerId, BattlePlayer>&, uint64_t, uint64_t) override;
    ModeState state() const override { return state_; }
    void decorate(BattleResult&, const std::unordered_map<PlayerId, BattlePlayer>&) const override;
private:
    void spawnWave(std::unordered_map<PlayerId, BattlePlayer>&);
    ModeState state_;
    size_t party_size_ = 0;
    uint64_t next_npc_ = kFirstNpcId, sequence_ = 0;
};
std::unique_ptr<GameMode> makeGameMode(ModeId id);
} // namespace miniarena
