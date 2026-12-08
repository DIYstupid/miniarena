#pragma once
#include <algorithm>
#include <cstdint>
#include <sstream>
#include <string>
#include <unordered_set>
#include <vector>

namespace miniarena {
struct SettlementEntry {
    uint64_t player_id = 0;
    int32_t kills = 0, deaths = 0, damage_dealt = 0, damage_taken = 0, rank = 0;
    int32_t team_id = 0;
    bool won = false;
};
struct BattleResult {
    std::string match_id; // 128 random bits encoded as 32 lowercase hex characters.
    uint64_t room_id = 0;
    uint64_t ticks = 0; // Authoritative simulation duration, not wall-clock time.
    std::vector<SettlementEntry> players;
    int mode = 0, winner_team = 0, team1_score = 0, team2_score = 0, finish_reason = 0;
};
enum class SaveResult { Stored, AlreadyStored, RetryableFailure, Conflict };

// Stable numeric representation for detecting accidental same-ID/different-result reuse.
inline std::string canonicalResult(const BattleResult& result) {
    auto entries = result.players;
    std::sort(entries.begin(), entries.end(), [](const auto& a, const auto& b) { return a.player_id < b.player_id; });
    std::ostringstream out;
    out << result.room_id << ',' << result.ticks;
    for (const auto& p : entries)
        out << ';' << p.player_id << ',' << p.kills << ',' << p.deaths << ','
            << p.damage_dealt << ',' << p.damage_taken << ',' << p.rank;
    // Preserve the original sandbox encoding for replaying pre-mode records.
    if (result.mode != 0) {
        out << "|v2," << result.mode << ',' << result.winner_team << ',' << result.team1_score << ',' << result.team2_score << ',' << result.finish_reason;
        for (const auto& p : entries) out << ';' << p.player_id << ',' << p.team_id << ',' << p.won;
    }
    return out.str();
}
inline bool validResult(const BattleResult& r) {
    if (r.match_id.size() != 32 || r.room_id == 0 || r.players.empty()) return false;
    for (char c : r.match_id) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    if (r.mode < 0 || r.mode > 2 || r.winner_team < 0 || r.winner_team > 2 ||
        r.team1_score < 0 || r.team2_score < 0) return false;
    if (r.mode == 0 && (r.winner_team || r.team1_score || r.team2_score || r.finish_reason)) return false;
    if (r.mode == 1 && (r.players.size() != 4 || r.finish_reason < 1 || r.finish_reason > 3)) return false;
    if (r.mode == 2 && (r.players.size() < 2 || r.players.size() > 4 || r.finish_reason < 2 || r.finish_reason > 5)) return false;
    int team1 = 0, team2 = 0;
    int64_t pve_kills = 0, pve_deaths = 0;
    int64_t kills1 = 0, kills2 = 0;
    std::unordered_set<uint64_t> ids;
    for (const auto& p : r.players) {
        if (!p.player_id || p.player_id >= (uint64_t{1} << 63) || !ids.insert(p.player_id).second || p.kills < 0 || p.deaths < 0 ||
            p.damage_dealt < 0 || p.damage_taken < 0 || p.rank < 1 ||
            static_cast<size_t>(p.rank) > r.players.size()) return false;
        if (r.mode == 0 && (p.team_id || p.won)) return false;
        if (r.mode == 2) {
            if (p.team_id != 1 || p.won != (r.winner_team == 1)) return false;
            pve_kills += p.kills; pve_deaths += p.deaths;
        }
        if (r.mode == 1) {
            if (p.team_id == 1) { ++team1; kills1 += p.kills; }
            else if (p.team_id == 2) { ++team2; kills2 += p.kills; }
            else return false;
            if (p.won != (r.winner_team != 0 && p.team_id == r.winner_team)) return false;
        }
    }
    if (r.mode == 0) return true;
    if (r.mode == 2) {
        const int expected = r.finish_reason == 4 ? 1 : r.finish_reason == 3 ? 0 : 2;
        return r.winner_team == expected && pve_kills == r.team1_score && pve_deaths == r.team2_score;
    }
    if (team1 != 2 || team2 != 2 || kills1 != r.team1_score || kills2 != r.team2_score) return false;
    const int expected = r.finish_reason == 3 || kills1 == kills2 ? 0 : kills1 > kills2 ? 1 : 2;
    return r.winner_team == expected;
}
} // namespace miniarena
