#include <gtest/gtest.h>
#include <atomic>
#include <future>
#include <stdexcept>
#include "game/lobby_executor.h"
#include "game/room_manager.h"
#include "game/logic_worker.h"
#include "game/battle_manager.h"
#include "network/event_loop.h"
#include "network/acceptor.h"

using namespace miniarena;
using namespace std::chrono_literals;

TEST(LobbyOwnership, ConcurrentProducersUseOneOwnerAndKeepProducerOrder) {
    LobbyExecutor lobby;
    RoomManager rooms; // intentionally not synchronized: accessed only by owner
    std::thread::id owner;
    std::vector<int> last(4, -1);
    int processed = 0;
    bool correct = true;
    std::atomic<int> rejected{0};
    lobby.start(1h, {});
    std::vector<std::thread> producers;
    for (int p = 0; p < 4; ++p) {
        producers.emplace_back([&, p] {
            for (int i = 0; i < 100; ++i) {
                if (!lobby.post([&, p, i] {
                    if (processed == 0) owner = std::this_thread::get_id();
                    correct &= owner == std::this_thread::get_id() && last[p] + 1 == i;
                    last[p] = i;
                    auto id = rooms.createRoom(2);
                    auto* room = rooms.getRoom(id);
                    room->addPlayer(1, "a");
                    room->addPlayer(2, "b");
                    room->playerReady(1);
                    room->playerReady(2);
                    correct &= room->startBattle() && !room->startBattle();
                    rooms.destroyRoom(id);
                    ++processed;
                })) ++rejected;
            }
        });
    }
    for (auto& t : producers) t.join();
    lobby.stop();
    EXPECT_EQ(rejected, 0);
    EXPECT_EQ(processed, 400);
    EXPECT_TRUE(correct);
    EXPECT_EQ(rooms.roomCount(), 0);
    EXPECT_NE(owner, std::this_thread::get_id());
    EXPECT_FALSE(lobby.post([] {}));
}

TEST(LobbyOwnership, ExceptionsDoNotAbandonAcceptedTasks) {
    LobbyExecutor lobby;
    int count = 0;
    lobby.start(1h, {});
    ASSERT_TRUE(lobby.post([] { throw std::runtime_error("injected failure"); }));
    ASSERT_TRUE(lobby.post([&] { ++count; }));
    lobby.stop();
    EXPECT_EQ(count, 1);
    lobby.stop();
}

TEST(LobbyOwnership, StopRacingWithProducersDrainsExactlyAcceptedWork) {
    LobbyExecutor lobby;
    std::atomic<int> accepted{0};
    int executed = 0;
    std::promise<void> first_post;
    auto ready = first_post.get_future();
    lobby.start(1h, {});
    std::thread producer([&] {
        for (int i = 0; i < 10000; ++i) {
            if (lobby.post([&] { ++executed; })) ++accepted;
            if (i == 0) first_post.set_value();
        }
    });
    ready.wait();
    lobby.stop();
    producer.join();
    EXPECT_GT(accepted, 0);
    EXPECT_EQ(executed, accepted);
    EXPECT_FALSE(lobby.post([] {}));
}

TEST(LobbyOwnership, PeriodicWorkAndCommandsShareOwner) {
    LobbyExecutor lobby;
    std::promise<std::thread::id> periodic_id;
    std::promise<std::thread::id> task_id;
    auto pf = periodic_id.get_future();
    auto tf = task_id.get_future();
    bool notified = false;
    lobby.start(1ms, [&] {
        if (!notified) { notified = true; periodic_id.set_value(std::this_thread::get_id()); }
    });
    lobby.post([&] { task_id.set_value(std::this_thread::get_id()); });
    EXPECT_EQ(pf.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(tf.wait_for(2s), std::future_status::ready);
    lobby.stop();
    if (notified) EXPECT_EQ(pf.get(), tf.get());
}

TEST(ThreadLifecycle, ImmediateStopAndIndependentInstances) {
    for (int i = 0; i < 30; ++i) {
        LobbyExecutor lobby;
        lobby.start(1h, {});
        lobby.stop();
        EventLoop io;
        io.start();
        io.stop();
        io.stop();
        BattleManager battle(2);
        battle.start();
        battle.stop();
        battle.stop();
    }
}

TEST(ThreadLifecycle, WorkerCopiesRoomIdentityAndJoinsBeforeCallbackLifetimeEnds) {
    std::atomic<int> sent{0};
    LogicWorker worker(0);
    std::promise<void> first_message;
    auto ready = first_message.get_future();
    worker.setSendCallback([&](PlayerId, RoomId, uint64_t, uint32_t, const std::string&) {
        if (sent.fetch_add(1) == 0) first_message.set_value();
    });
    worker.start();
    {
        Room room(1, 1);
        BattlePlayer p;
        p.id = 42;
        worker.addRoom(&room, {{42, p}});
    } // queued room operation must not retain the Room pointer
    EXPECT_EQ(ready.wait_for(2s), std::future_status::ready);
    worker.stop();
    EXPECT_GT(sent.load(), 0);
    EXPECT_FALSE(worker.getSnapshot(1).empty());
}

TEST(ThreadLifecycle, BindFailureIsReportedToCaller) {
    auto occupied = Socket::createTcp();
    occupied.bind(0);
    occupied.listen();
    sockaddr_in addr{};
    socklen_t len = sizeof(addr);
    ASSERT_EQ(getsockname(occupied.fd(), reinterpret_cast<sockaddr*>(&addr), &len), 0);
    EventLoop io;
    Acceptor acceptor(ntohs(addr.sin_port), {&io});
    EXPECT_THROW(acceptor.start(), std::runtime_error);
    acceptor.stop();
}
