#pragma once

#include <cstdint>
#include <string>
#include <unordered_map>
#include "player.h"

namespace miniarena {

// Combat attributes for a player inside a battle room.
struct BattlePlayer {
    PlayerId id = 0;
    uint64_t connection_epoch = 1;
    std::string username;

    // Position & direction
    float pos_x = 0.0f;
    float pos_y = 0.0f;
    float dir_x = 0.0f;
    float dir_y = 1.0f;

    bool moving = false; // Persistent input intent; only Tick integrates position.
    int32_t attack_cooldown_ms = 0;

    // Stats
    int32_t hp         = 1000;
    int32_t max_hp     = 1000;
    int32_t atk        = 100;
    int32_t def        = 50;
    float   move_speed = 200.0f;  // pixels/sec

    bool alive = true;
    int32_t team_id = 0; // 0 is neutral/legacy sandbox.
    float spawn_x = 0, spawn_y = 0;
    uint32_t respawn_ticks = 0;

    // Skill cooldowns: skill_id → remaining cooldown (ms)
    std::unordered_map<int32_t, int32_t> cooldowns;

    // Battle statistics
    int32_t kills        = 0;
    int32_t deaths       = 0;
    int32_t damage_dealt = 0;
    int32_t damage_taken = 0;
};

}  // namespace miniarena
