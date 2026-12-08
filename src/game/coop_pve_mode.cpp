#include "game_mode.h"
#include <algorithm>
#include <cmath>
#include <limits>
#include <stdexcept>
namespace miniarena {
void CoopPveMode::initialize(std::unordered_map<PlayerId, BattlePlayer>& entities) {
    if (entities.size() < 2 || entities.size() > 4) throw std::invalid_argument("PvE requires 2-4 players");
    std::vector<PlayerId> ids;
    for (const auto& [id, p] : entities) {
        if (!id || id >= kFirstNpcId || p.id != id || p.kind != EntityKind::Player)
            throw std::invalid_argument("Invalid PvE player entity");
        ids.push_back(id);
    }
    std::sort(ids.begin(), ids.end());
    party_size_ = ids.size(); state_ = {}; state_.total_waves = 3;
    next_npc_ = kFirstNpcId; sequence_ = 0;
    for (size_t i = 0; i < ids.size(); ++i) {
        auto& p = entities.at(ids[i]); p.team_id = 1;
        p.pos_x = p.spawn_x = -100; p.pos_y = p.spawn_y = static_cast<float>(i) * 40 - 60;
        p.moving = false; p.respawn_ticks = 0;
    }
    spawnWave(entities);
}
void CoopPveMode::spawnWave(std::unordered_map<PlayerId, BattlePlayer>& entities) {
    ++state_.wave;
    const bool boss = state_.wave == state_.total_waves;
    const size_t count = boss ? 1 : party_size_ + state_.wave - 1;
    for (size_t i = 0; i < count; ++i) {
        BattlePlayer npc; npc.id = next_npc_++; npc.kind = boss ? EntityKind::Boss : EntityKind::Monster;
        npc.team_id = 2; npc.hp = npc.max_hp = boss ? 1200 : 250;
        npc.atk = boss ? 130 : 65; npc.def = boss ? 40 : 20;
        npc.move_speed = boss ? 90 : 100;
        npc.pos_x = 100; npc.pos_y = static_cast<float>(i) * 40 - 60;
        entities.emplace(npc.id, npc);
    }
    state_.remaining_enemies = static_cast<int>(count); state_.boss_alive = boss;
}
std::vector<Command> CoopPveMode::serverCommands(const std::unordered_map<PlayerId, BattlePlayer>& entities) {
    std::vector<PlayerId> enemies;
    for (const auto& [id, e] : entities) if (e.kind != EntityKind::Player && e.alive) enemies.push_back(id);
    std::sort(enemies.begin(), enemies.end());
    std::vector<Command> commands;
    if (state_.finished) return commands;
    for (auto id : enemies) {
        const auto& npc = entities.at(id);
        PlayerId target = 0; double distance = std::numeric_limits<double>::infinity();
        for (const auto& [pid, p] : entities) {
            if (p.kind != EntityKind::Player || !p.alive) continue;
            double d = std::hypot(double(p.pos_x) - npc.pos_x, double(p.pos_y) - npc.pos_y);
            if (d < distance || (d == distance && pid < target)) { target = pid; distance = d; }
        }
        Command movement{CommandType::STOP_MOVE, id}; movement.sequence = ++sequence_;
        if (target && distance > 60) {
            movement.type = CommandType::MOVE;
            movement.move_dir_x = entities.at(target).pos_x - npc.pos_x;
            movement.move_dir_y = entities.at(target).pos_y - npc.pos_y;
        }
        commands.push_back(movement);
        if (target && distance <= 60) {
            Command attack{CommandType::ATTACK, id}; attack.sequence = ++sequence_; attack.target_id = target;
            if (npc.kind == EntityKind::Boss && distance <= 50 &&
                (!npc.cooldowns.contains(1) || npc.cooldowns.at(1) <= 0)) {
                attack.type = CommandType::SKILL; attack.skill_id = 1;
            }
            commands.push_back(attack);
        }
    }
    return commands;
}
bool CoopPveMode::afterTick(std::unordered_map<PlayerId, BattlePlayer>& entities, uint64_t tick, uint64_t limit) {
    if (state_.finished) return true;
    int survivors = 0;
    state_.team1_score = state_.team2_score = state_.remaining_enemies = 0; state_.boss_alive = false;
    for (const auto& [id, e] : entities) {
        if (e.kind == EntityKind::Player) {
            survivors += e.alive; state_.team1_score += e.kills; state_.team2_score += e.deaths;
        } else if (e.alive) { ++state_.remaining_enemies; state_.boss_alive |= e.kind == EntityKind::Boss; }
    }
    if (!survivors) { state_.winner_team = 2; state_.finish_reason = 5; }
    else if (!state_.remaining_enemies && state_.wave == state_.total_waves) {
        state_.winner_team = 1; state_.finish_reason = 4;
    } else if (limit && tick >= limit) { state_.winner_team = 2; state_.finish_reason = 2; }
    state_.finished = state_.finish_reason != 0;
    if (!state_.finished && !state_.remaining_enemies) spawnWave(entities);
    return state_.finished;
}
void CoopPveMode::decorate(BattleResult& result, const std::unordered_map<PlayerId, BattlePlayer>& entities) const {
    result.mode = 2; result.winner_team = state_.finished ? state_.winner_team : 0;
    result.finish_reason = state_.finished ? state_.finish_reason : 3;
    result.team1_score = result.team2_score = 0;
    for (auto& p : result.players) {
        const auto& e = entities.at(p.player_id);
        result.team1_score += e.kills; result.team2_score += e.deaths;
        p.team_id = 1; p.won = result.winner_team == 1;
        p.rank = result.winner_team == 2 ? 2 : 1;
    }
}
} // namespace miniarena
