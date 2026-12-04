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
};
struct BattleResult {
    std::string match_id; // 128 random bits encoded as 32 lowercase hex characters.
    uint64_t room_id = 0;
    uint64_t ticks = 0; // Authoritative simulation duration, not wall-clock time.
    std::vector<SettlementEntry> players;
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
    return out.str();
}
inline bool validResult(const BattleResult& r) {
    if (r.match_id.size() != 32 || r.room_id == 0 || r.players.empty()) return false;
    for (char c : r.match_id) if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
    std::unordered_set<uint64_t> ids;
    for (const auto& p : r.players)
        if (!p.player_id || !ids.insert(p.player_id).second || p.kills < 0 || p.deaths < 0 ||
            p.damage_dealt < 0 || p.damage_taken < 0 || p.rank < 1 ||
            static_cast<size_t>(p.rank) > r.players.size()) return false;
    return true;
}
} // namespace miniarena
