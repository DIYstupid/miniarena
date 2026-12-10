#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <queue>
#include <shared_mutex>
#include <unordered_map>
#include <variant>
#include <vector>

#include "player.h"
#include "common/battle_result.h"
#include "room.h"
#include "battle_player.h"
#include "command.h"
#include "tick_engine.h"
#include "aoi_grid.h"
#include "broadcaster.h"

namespace miniarena {

class Room;

// Operation types for thread-safe async dispatch to LogicWorker.
enum class RoomOp : uint8_t { AddRoom, RemoveRoom, MarkDisconnected, Reconnect, FinishRoom };

struct PendingOp {
    RoomOp type;
    RoomId room_id = 0;
    PlayerId player_id = 0;
    // Owned pointer for addRoom data (to avoid copying std::unordered_map in variant)
    std::shared_ptr<void> data;  // actually std::unordered_map<PlayerId, BattlePlayer>
    uint64_t epoch = 1;
    std::function<void(bool, std::string)> completion;
    std::string match_id;
    uint64_t max_ticks = 1200;
    ModeId mode = ModeId::Sandbox;
};

// A single logic thread that owns a set of rooms.
// Each room is bound to exactly one LogicWorker for its lifetime.
// Runs a 20 Hz tick loop.
class LogicWorker {
public:
    explicit LogicWorker(int id);
    ~LogicWorker();

    LogicWorker(const LogicWorker&) = delete;
    LogicWorker& operator=(const LogicWorker&) = delete;

    void start();
    void stop();

    // Room management (thread-safe: enqueues operation)
    void addRoom(Room* room,
                 std::unordered_map<PlayerId, BattlePlayer> init_players,
                 std::string match_id = {}, uint64_t max_ticks = 1200);
    void removeRoom(RoomId room_id);
    void finishRoom(RoomId room_id);
    void setFinishCallback(std::function<void(BattleResult)> cb) { finish_cb_ = std::move(cb); }

    // IO thread pushes commands here (already thread-safe via CommandQueue)
    void pushCommand(Command cmd);

    // P5: Reconnect support (thread-safe: enqueues operation)
    void markDisconnected(PlayerId player_id, RoomId room_id, uint64_t epoch = 1);
    void reconnect(PlayerId player, RoomId room, uint64_t epoch,
                   std::function<void(bool, std::string)> completion);
    std::string getSnapshot(RoomId room_id) const;

    // Send callback for broadcasting to connections
    using SendCallback = std::function<void(PlayerId, RoomId, uint64_t, uint32_t, const std::string&)>;
    void setSendCallback(SendCallback cb);
    [[nodiscard]] int id() const noexcept { return id_; }

private:
    void run();
    void drainPendingOps();
    void tick();

    int id_;
    std::atomic<bool> running_{false};
    std::thread thread_;

    std::vector<int64_t> tick_durations_;
    int64_t tick_count_ = 0;
    // Worker-owned, reset each Tick; exported only when metrics are enabled.
    uint64_t metric_rooms_=0, metric_humans_=0, metric_npcs_=0, metric_commands_=0, metric_broadcasts_=0, metric_bytes_=0;
    std::queue<PendingOp> pending_ops_;
    mutable std::mutex pending_mtx_;
    std::condition_variable pending_cv_;
    mutable std::shared_mutex rooms_mtx_;

    CommandQueue cmd_queue_;
    SendCallback send_cb_;
    std::function<void(BattleResult)> finish_cb_;
    struct RoomState {
        TickEngine engine;
        AoiGrid aoi;
        uint64_t tick = 0;
        std::string match_id;
        uint64_t max_ticks = 1200;
        bool finished = false;
        ModeId mode_id = ModeId::Sandbox;
        std::unique_ptr<GameMode> mode;
        std::unordered_map<PlayerId, BattlePlayer> players;
        std::unordered_map<PlayerId, std::chrono::steady_clock::time_point> disconnected;
    };
    static BattleResult freeze(RoomId id, RoomState& state);
    std::unordered_map<RoomId, RoomState> rooms_;
};

}  // namespace miniarena
