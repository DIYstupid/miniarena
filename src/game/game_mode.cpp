#include "game_mode.h"
#include <algorithm>
#include <stdexcept>
namespace miniarena {
void TeamPvpMode::initialize(std::unordered_map<PlayerId, BattlePlayer>& players) {
    if (players.size() != 4) throw std::invalid_argument("Team PvP requires exactly four players");
    std::vector<PlayerId> ids;
    for (const auto& [id, p] : players) ids.push_back(id);
    std::sort(ids.begin(), ids.end());
    for (size_t i = 0; i < ids.size(); ++i) {
        auto& p = players.at(ids[i]);
        p.team_id = static_cast<int>(i % 2) + 1;
        p.spawn_x = p.team_id == 1 ? -200.f : 200.f;
        p.spawn_y = i < 2 ? -40.f : 40.f;
        p.pos_x = p.spawn_x; p.pos_y = p.spawn_y;
        p.dir_x = p.team_id == 1 ? 1.f : -1.f; p.dir_y = 0;
        p.moving = false; p.respawn_ticks = 0;
    }
    state_ = {};
}
void TeamPvpMode::beforeTick(std::unordered_map<PlayerId, BattlePlayer>& players,
                             const std::unordered_set<PlayerId>& disconnected) {
    for (auto& [id, p] : players) {
        if (p.alive || disconnected.contains(id) || p.respawn_ticks == 0) continue;
        if (--p.respawn_ticks != 0) continue;
        p.alive = true; p.hp = p.max_hp;
        p.pos_x = p.spawn_x; p.pos_y = p.spawn_y;
        p.moving = false; p.dir_x = p.team_id == 1 ? 1.f : -1.f; p.dir_y = 0;
        p.attack_cooldown_ms = 0; p.cooldowns.clear();
    }
}
bool TeamPvpMode::afterTick(std::unordered_map<PlayerId, BattlePlayer>& players,
                            uint64_t tick, uint64_t max_ticks) {
    if (state_.finished) return true;
    state_.team1_score = state_.team2_score = 0;
    for (auto& [id, p] : players) {
        if (!p.alive && p.respawn_ticks == 0) p.respawn_ticks = kRespawnTicks;
        if (p.team_id == 1) state_.team1_score += p.kills;
        else if (p.team_id == 2) state_.team2_score += p.kills;
    }
    state_.finished = state_.team1_score >= score_limit_ || state_.team2_score >= score_limit_ ||
                      (max_ticks > 0 && tick >= max_ticks);
    if (state_.finished) state_.finish_reason = state_.team1_score >= score_limit_ || state_.team2_score >= score_limit_ ? 1 : 2;
    if (state_.finished) state_.winner_team = state_.team1_score == state_.team2_score ? 0 :
                                             state_.team1_score > state_.team2_score ? 1 : 2;
    return state_.finished;
}
void TeamPvpMode::decorate(BattleResult& result, const std::unordered_map<PlayerId, BattlePlayer>& players) const {
    result.mode = 1; result.winner_team = state_.winner_team;
    result.finish_reason = state_.finished ? state_.finish_reason : 3;
    result.team1_score = state_.team1_score; result.team2_score = state_.team2_score;
    for (auto& entry : result.players) {
        entry.team_id = players.at(entry.player_id).team_id;
        entry.won = state_.finished && state_.winner_team != 0 && entry.team_id == state_.winner_team;
        entry.rank = state_.winner_team == 0 || entry.won ? 1 : 2;
    }
}
std::unique_ptr<GameMode> makeGameMode(ModeId id) {
    if (id == ModeId::CoopPve) return std::make_unique<CoopPveMode>();
    if (id == ModeId::Sandbox) return nullptr;
    if (id == ModeId::TeamPvp) return std::make_unique<TeamPvpMode>();
    throw std::invalid_argument("Unsupported game mode");
}
} // namespace miniarena
