#include "tick_engine.h"
#include "broadcaster.h"
#include "aoi_grid.h"
#include "messages.pb.h"

#include <spdlog/spdlog.h>
#include <algorithm>
#include <cmath>

namespace miniarena {

const SkillDef kSkills[3] = {
    {1, "重击",   3000, 1.5f, 50.0f,  false, 0.0f},
    {2, "旋风斩", 5000, 0.8f, 80.0f,  true,  60.0f},
    {3, "突进",   8000, 0.5f, 200.0f, false, 0.0f},
};

int32_t TickEngine::calcDamage(int32_t atk, int32_t def) {
    int32_t raw = atk - def / 2;
    return std::max(1, raw);
}

bool TickEngine::isDuplicate(PlayerId pid, uint64_t seq) {
    auto it = last_seq_.find(pid);
    if (it != last_seq_.end() && seq <= it->second) {
        return true;
    }
    last_seq_[pid] = seq;
    return false;
}

void TickEngine::processMove(BattlePlayer& p, float dir_x, float dir_y,
                              float dt_sec) {
    // Normalize direction
    double len = std::hypot(static_cast<double>(dir_x), static_cast<double>(dir_y));
    if (len < 0.0001f) return;

    float ndx = dir_x / len;
    float ndy = dir_y / len;

    float dist = p.move_speed * dt_sec;
    p.pos_x = std::clamp(p.pos_x + ndx * dist, -kWorldLimit, kWorldLimit);
    p.pos_y = std::clamp(p.pos_y + ndy * dist, -kWorldLimit, kWorldLimit);
    p.dir_x = ndx;
    p.dir_y = ndy;
}

void TickEngine::processAttack(BattlePlayer& attacker, BattlePlayer& target,
                                Broadcaster* bc) {
    if (!attacker.alive || !target.alive || attacker.id == target.id ||
        attacker.attack_cooldown_ms > 0 ||
        (attacker.team_id != 0 && attacker.team_id == target.team_id)) return;

    // Range check (simple: arbitrary 60px)
    float dx = target.pos_x - attacker.pos_x;
    float dy = target.pos_y - attacker.pos_y;
    float dist = std::sqrt(dx * dx + dy * dy);

    if (dist > 60.0f) {
        // Out of range — ignore
        return;
    }

    attacker.attack_cooldown_ms = kAttackCooldownMs;
    int32_t dmg = std::min(target.hp, calcDamage(attacker.atk, target.def));
    target.hp -= dmg;
    target.damage_taken += dmg;
    attacker.damage_dealt += dmg;

    if (target.hp <= 0) {
        target.hp = 0;
        target.alive = false;
        target.deaths++;
        attacker.kills++;

        // Broadcast death
        if (bc) {
            miniarena::PlayerDeathNotify notify;
            notify.set_player_id(target.kind == EntityKind::Player ? target.id : 0);
            notify.set_entity_id(target.id); notify.set_entity_kind(static_cast<int>(target.kind));
            notify.set_killer_id(attacker.kind == EntityKind::Player ? attacker.id : 0);
            notify.set_killer_entity_id(attacker.id);
            notify.set_death_count(target.deaths);
            std::string data;
            notify.SerializeToString(&data);
            bc->broadcastToRoom(4005, data);
        }
    }
}

void TickEngine::processSkill(BattlePlayer& caster, BattlePlayer* target,
                               const Command& cmd, Broadcaster* bc) {
    if (!caster.alive) return;
    if (cmd.skill_id < 1 || cmd.skill_id > kNumSkills) return;

    const auto& skill = kSkills[cmd.skill_id - 1];

    // Cooldown check
    auto it = caster.cooldowns.find(cmd.skill_id);
    if (it != caster.cooldowns.end() && it->second > 0) {
        return;  // on cooldown
    }

    if (!target || !target->alive || target->id == caster.id ||
        (caster.team_id != 0 && caster.team_id == target->team_id)) return;
    if (std::hypot(target->pos_x - caster.pos_x, target->pos_y - caster.pos_y) > skill.range)
        return;

    // Set cooldown only for a valid, in-range cast.
    caster.cooldowns[cmd.skill_id] = skill.cooldown_ms;

    if (skill.aoe) {
        // AOE: damage all nearby players (handled by caller with AOI)
        // For now, just damage the primary target
        if (target && target->alive) {
            int32_t dmg = std::min(target->hp, static_cast<int32_t>(calcDamage(caster.atk, target->def) * skill.damage_ratio));
            target->hp -= dmg;
            target->damage_taken += dmg;
            caster.damage_dealt += dmg;

            if (target->hp <= 0) {
                target->hp = 0;
                target->alive = false;
                target->deaths++;
                caster.kills++;
                if (bc) {
                    miniarena::PlayerDeathNotify notify;
                    notify.set_player_id(target->kind == EntityKind::Player ? target->id : 0);
                    notify.set_entity_id(target->id); notify.set_entity_kind(static_cast<int>(target->kind));
                    notify.set_killer_id(caster.kind == EntityKind::Player ? caster.id : 0);
                    notify.set_killer_entity_id(caster.id);
                    notify.set_death_count(target->deaths);
                    bc->broadcastToRoom(4005, notify.SerializeAsString());
                }
            }
        }
    } else {
        if (target && target->alive) {
            float dx = target->pos_x - caster.pos_x;
            float dy = target->pos_y - caster.pos_y;
            float dist = std::sqrt(dx * dx + dy * dy);

            if (dist <= skill.range) {
                int32_t dmg = std::min(target->hp, static_cast<int32_t>(calcDamage(caster.atk, target->def) * skill.damage_ratio));
                target->hp -= dmg;
                target->damage_taken += dmg;
                caster.damage_dealt += dmg;

                if (target->hp <= 0) {
                    target->hp = 0;
                    target->alive = false;
                    target->deaths++;
                    caster.kills++;

                    if (bc) {
                        miniarena::PlayerDeathNotify notify;
                        notify.set_player_id(target->kind == EntityKind::Player ? target->id : 0);
                        notify.set_entity_id(target->id); notify.set_entity_kind(static_cast<int>(target->kind));
                        notify.set_killer_id(caster.kind == EntityKind::Player ? caster.id : 0);
                        notify.set_killer_entity_id(caster.id);
                        notify.set_death_count(target->deaths);
                        std::string data;
                        notify.SerializeToString(&data);
                        bc->broadcastToRoom(4005, data);
                    }
                }
            }
        }
    }
}

void TickEngine::updateCooldowns(
    std::unordered_map<PlayerId, BattlePlayer>& players, int32_t dt_ms) {
    for (auto& [pid, p] : players) {
        p.attack_cooldown_ms = std::max(0, p.attack_cooldown_ms - dt_ms);
        for (auto it = p.cooldowns.begin(); it != p.cooldowns.end(); ) {
            it->second -= dt_ms;
            if (it->second <= 0) {
                it = p.cooldowns.erase(it);
            } else {
                ++it;
            }
        }
    }
}

TickEngine::TickResult TickEngine::processTick(
    std::unordered_map<PlayerId, BattlePlayer>& players,
    std::vector<Command> cmds,
    Broadcaster* bc,
    AoiGrid* aoi) {

    TickResult result;
    float dt_sec = kTickIntervalMs / 1000.0f;

    // Fixed phases: advance timers, accept input, integrate once, resolve combat.
    updateCooldowns(players, kTickIntervalMs);
    std::vector<Command> actions;
    for (const auto& cmd : cmds) {
        auto pit = players.find(cmd.player_id);
        if (pit == players.end() || !pit->second.alive) continue;
        if (cmd.type == CommandType::MOVE &&
            (!std::isfinite(cmd.move_dir_x) || !std::isfinite(cmd.move_dir_y))) continue;
        if (cmd.type == CommandType::SKILL &&
            (!std::isfinite(cmd.skill_target_x) || !std::isfinite(cmd.skill_target_y))) continue;
        if (isDuplicate(cmd.player_id, cmd.sequence)) continue;
        auto& p = pit->second;
        switch (cmd.type) {
        case CommandType::MOVE: {
            double length = std::hypot(static_cast<double>(cmd.move_dir_x),
                                       static_cast<double>(cmd.move_dir_y));
            p.moving = length >= 0.0001;
            p.dir_x = p.moving ? cmd.move_dir_x / length : 0;
            p.dir_y = p.moving ? cmd.move_dir_y / length : 0;
            break;
        }
        case CommandType::STOP_MOVE:
            p.moving = false;
            p.dir_x = p.dir_y = 0;
            break;
        case CommandType::LEAVE:
            p.alive = false;
            p.moving = false;
            break;
        case CommandType::ATTACK:
        case CommandType::SKILL:
            actions.push_back(cmd);
            break;
        }
    }
    for (auto& [pid, p] : players)
        if (p.alive && p.moving) processMove(p, p.dir_x, p.dir_y, dt_sec);
    for (const auto& cmd : actions) {
        auto& p = players.at(cmd.player_id);
        auto target = players.find(cmd.target_id);
        if (cmd.type == CommandType::ATTACK) {
            if (target != players.end()) processAttack(p, target->second, bc);
        } else {
            processSkill(p, target != players.end() ? &target->second : nullptr, cmd, bc);
        }
    }
    // Wire state is assembled once per recipient by the room owner.
    for (auto& [pid, p] : players) {
        if (!p.alive) p.moving = false;
        if (aoi) aoi->update(pid, p.pos_x, p.pos_y);
    }

    return result;
}

}  // namespace miniarena
