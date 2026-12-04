#include <gtest/gtest.h>
#include <future>
#include <set>
#include <tuple>
#include "game/logic_worker.h"
#include "messages.pb.h"

using namespace miniarena;
using namespace std::chrono_literals;

static BattlePlayer player(PlayerId id, float x = 0) {
    BattlePlayer p; p.id = id; p.pos_x = x; return p;
}

TEST(WorkerSimulation, RoomsAndAoiStayIsolatedWithOneStatePerRecipientPerTick) {
    LogicWorker worker(0);
    Room first(101, 3), second(102, 2);
    worker.addRoom(&first, {{1, player(1)}, {2, player(2, 10)}, {3, player(3, 1000)}});
    worker.addRoom(&second, {{4, player(4)}, {5, player(5, 10)}});
    Command move{CommandType::MOVE, 1}; move.room_id = 101; move.sequence = 1; move.move_dir_x = 1;
    worker.pushCommand(move);
    // This player does not belong to room 102, so the command must not affect room 101.
    Command bad{CommandType::STOP_MOVE, 1}; bad.room_id = 102; bad.sequence = 999;
    worker.pushCommand(bad);
    std::promise<void> done; auto ready = done.get_future();
    bool signaled = false;
    std::set<std::tuple<PlayerId, uint64_t, uint64_t>> deliveries;
    worker.setSendCallback([&](PlayerId recipient, RoomId, uint64_t, uint32_t message, const std::string& data) {
        if (message != 4004) return;
        BattleStateNotify state; ASSERT_TRUE(state.ParseFromString(data));
        EXPECT_GT(state.tick(), 0);
        EXPECT_TRUE(deliveries.emplace(recipient, state.room_id(), state.tick()).second);
        std::set<PlayerId> visible;
        for (const auto& p : state.players()) visible.insert(p.player_id());
        if (recipient == 1 || recipient == 2) {
            EXPECT_EQ(state.room_id(), 101);
            EXPECT_EQ(visible, (std::set<PlayerId>{1, 2}));
        } else if (recipient == 3) {
            EXPECT_EQ(visible, (std::set<PlayerId>{3}));
        } else {
            EXPECT_EQ(state.room_id(), 102);
            EXPECT_EQ(visible, (std::set<PlayerId>{4, 5}));
        }
        // Callback can read a snapshot without deadlocking the owner.
        BattleSnapshotNotify snap;
        EXPECT_TRUE(snap.ParseFromString(worker.getSnapshot(state.room_id())));
        EXPECT_EQ(snap.current_tick(), state.tick());
        if (state.tick() >= 3 && !signaled) { signaled = true; done.set_value(); }
    });
    worker.start();
    auto status = ready.wait_for(2s);
    worker.stop();
    ASSERT_EQ(status, std::future_status::ready);
    BattleSnapshotNotify snapshot;
    ASSERT_TRUE(snapshot.ParseFromString(worker.getSnapshot(101)));
    for (const auto& p : snapshot.players()) if (p.player_id() == 1)
        EXPECT_FLOAT_EQ(p.position_x(), snapshot.current_tick() * 10);
    EXPECT_EQ(deliveries.size(), snapshot.current_tick() * 5);
}

TEST(WorkerSimulation, DeathNotificationExpandsOnlyToOwningRoom) {
    LogicWorker worker(0);
    Room first(1, 2), second(2, 1);
    auto victim = player(2); victim.hp = 1;
    worker.addRoom(&first, {{1, player(1)}, {2, victim}});
    worker.addRoom(&second, {{3, player(3)}});
    Command attack{CommandType::ATTACK, 1}; attack.room_id = 1; attack.target_id = 2; attack.sequence = 1;
    worker.pushCommand(attack);
    std::set<PlayerId> recipients;
    std::promise<void> done; auto ready = done.get_future(); bool signaled = false;
    worker.setSendCallback([&](PlayerId pid, RoomId, uint64_t, uint32_t message, const std::string& data) {
        if (message == 4005) {
            PlayerDeathNotify death; EXPECT_TRUE(death.ParseFromString(data));
            EXPECT_EQ(death.player_id(), 2); recipients.insert(pid);
        }
        if (recipients.size() == 2 && !signaled) { signaled = true; done.set_value(); }
    });
    worker.start(); auto status = ready.wait_for(2s); worker.stop();
    ASSERT_EQ(status, std::future_status::ready);
    EXPECT_EQ(recipients, (std::set<PlayerId>{1, 2}));
}

TEST(WorkerSimulation, RecreatedRoomResetsSequenceTickAndAoi) {
    LogicWorker worker(0); Room room(1, 1);
    worker.addRoom(&room, {{1, player(1)}});
    std::promise<void> done; auto ready = done.get_future();
    int phase = 0;
    worker.setSendCallback([&](PlayerId, RoomId, uint64_t, uint32_t message, const std::string& data) {
        if (message != 4004) return;
        BattleStateNotify state; ASSERT_TRUE(state.ParseFromString(data));
        if (phase == 0) {
            phase = 1;
            worker.removeRoom(1);
            worker.addRoom(&room, {{1, player(1)}, {2, player(2, 1000)}});
            Command move{CommandType::MOVE, 1}; move.room_id = 1; move.sequence = 1; move.move_dir_x = 1;
            worker.pushCommand(move);
        } else if (phase == 1) {
            EXPECT_EQ(state.tick(), 1);
            if (state.players_size() == 1 && state.players(0).player_id() == 1) {
                EXPECT_FLOAT_EQ(state.players(0).position_x(), 10);
                phase = 2; done.set_value();
            }
        }
    });
    Command move{CommandType::MOVE, 1}; move.room_id = 1; move.sequence = 999; move.move_dir_x = 1;
    worker.pushCommand(move);
    worker.start(); auto status = ready.wait_for(2s); worker.stop();
    ASSERT_EQ(status, std::future_status::ready);
}

TEST(WorkerSimulation, DisconnectStopsPersistentMovementAndRejectsQueuedInput) {
    LogicWorker worker(0); Room room(1, 2);
    worker.addRoom(&room, {{1, player(1)}, {2, player(2)}});
    Command move{CommandType::MOVE, 1}; move.room_id = 1; move.sequence = 1; move.move_dir_x = 1;
    worker.pushCommand(move);
    std::promise<void> done; auto ready = done.get_future(); bool marked = false, signaled = false;
    worker.setSendCallback([&](PlayerId recipient, RoomId, uint64_t, uint32_t message, const std::string& data) {
        if (message != 4004) return;
        BattleStateNotify state; ASSERT_TRUE(state.ParseFromString(data));
        if (!marked) {
            marked = true;
            worker.markDisconnected(1, 1);
            move.sequence = 2; worker.pushCommand(move);
        }
        if (state.tick() >= 2) {
            EXPECT_EQ(recipient, 2);
            for (const auto& p : state.players()) if (p.player_id() == 1) {
                EXPECT_FLOAT_EQ(p.position_x(), 10);
                EXPECT_FLOAT_EQ(p.direction_x(), 0);
            }
            if (!signaled) { signaled = true; done.set_value(); }
        }
    });
    worker.start(); auto status = ready.wait_for(2s); worker.stop();
    ASSERT_EQ(status, std::future_status::ready);
}
