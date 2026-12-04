#pragma once

#include <memory>
#include <vector>
#include <unordered_map>
#include <functional>
#include "player.h"
#include "battle_player.h"
#include "room.h"
#include "command.h"
#include "common/battle_result.h"
#include <chrono>
namespace miniarena {

class LogicWorker;
class SessionManager;
class RoomManager;
class MysqlClient;

// Manages battle lifecycle: start, tick dispatch, end, settlement.
class BattleManager {
public:
    BattleManager(int logic_threads, uint64_t max_ticks = 1200);
    ~BattleManager();
    // Controller lifecycle; business methods are lobby-thread only.
    void start();
    void stop();

    // Room → battle: create BattlePlayers from room, assign to LogicWorker.
    void startBattle(Room* room, SessionManager* sessions);

    // Battle → settlement: rank players, write MySQL, notify.
    void endBattle(RoomId room_id);
    using Post = std::function<bool(std::function<void()>)>;
    using Persist = std::function<SaveResult(const BattleResult&)>;
    using ResultCallback = std::function<void(const BattleResult&)>;
    void setSettlementCallbacks(Post post, Persist persist, ResultCallback settling, ResultCallback committed);
    void retrySettlements(); // Lobby timer; keeps frozen result until commit succeeds.
    size_t pendingSettlements() const { return pending_.size(); }

    // IO → Logic: dispatch a command to the room's owning LogicWorker.
    void dispatchCommand(RoomId room_id, Command cmd);

    // P5: Player disconnect from battle
    void onPlayerDisconnect(PlayerId player_id, RoomId room_id, uint64_t epoch);
    void reconnect(PlayerId player, RoomId room, uint64_t epoch,
                   std::function<void(bool, std::string)> completion);

    // Send callback wiring
    using SendCallback = std::function<void(PlayerId, RoomId, uint64_t, uint32_t, const std::string&)>;
    void setSendCallback(SendCallback cb);
    [[nodiscard]] size_t activeBattles() const noexcept { return room_to_worker_.size(); }

private:
    LogicWorker* assignWorker(RoomId room_id);
    void acceptResult(BattleResult result);
    static std::string newMatchId();
    struct PendingSettlement {
        BattleResult result;
        unsigned attempts = 0;
        bool conflict = false;
        std::chrono::steady_clock::time_point next_attempt{};
    };
    Post post_;
    Persist persist_;
    ResultCallback settling_, committed_;
    uint64_t max_ticks_;
    std::unordered_map<RoomId, std::string> match_ids_;
    std::unordered_map<RoomId, PendingSettlement> pending_;

    std::vector<std::unique_ptr<LogicWorker>> workers_;
    std::unordered_map<RoomId, LogicWorker*> room_to_worker_;
    SendCallback send_cb_;
};

}  // namespace miniarena
