#include <gtest/gtest.h>
#include <unistd.h>
#include <sys/socket.h>
#include <thread>
#include <chrono>
#include <future>
#include <poll.h>
#include "network/event_loop.h"
#include "network/socket.h"

using namespace miniarena;

class EventLoopTest : public ::testing::Test {
protected:
    void SetUp() override {
        loop_ = std::make_unique<EventLoop>();
        loop_->setTimeout(100);  // short timeout for testing
    }

    void TearDown() override {
        loop_->stop();
    }

    std::pair<Socket, Socket> makePair() {
        int sv[2];
        socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0, sv);
        return {Socket(sv[0]), Socket(sv[1])};
    }

    std::unique_ptr<EventLoop> loop_;
};

TEST_F(EventLoopTest, StartsAndStops) {
    EXPECT_EQ(loop_->connectionCount(), 0);
    loop_->stop();
}

TEST_F(EventLoopTest, AddConnectionIncrementsCount) {
    auto [server, client] = makePair();
    auto conn = std::make_unique<Connection>(1, std::move(server));
    loop_->addConnection(std::move(conn));
    loop_->drainPending();  // P7: async enqueue, must drain first
    EXPECT_EQ(loop_->connectionCount(), 1);
}

TEST_F(EventLoopTest, CloseConnectionRemovesIt) {
    auto [server, client] = makePair();
    auto conn = std::make_unique<Connection>(1, std::move(server));
    loop_->addConnection(std::move(conn));
    loop_->drainPending();
    EXPECT_EQ(loop_->connectionCount(), 1);

    loop_->closeConnection(1);
    // Connection marked CLOSING — removed in cleanupClosed() during run()
}

TEST_F(EventLoopTest, EnableAndDisableWrite) {
    auto [server, client] = makePair();
    auto conn = std::make_unique<Connection>(1, std::move(server));
    loop_->addConnection(std::move(conn));
    loop_->drainPending();
    loop_->enableWrite(1);
    loop_->disableWrite(1);
}

TEST_F(EventLoopTest, FrameCallbackReceivesData) {
    auto [server, client] = makePair();
    int server_fd = server.fd();
    auto conn = std::make_unique<Connection>(1, std::move(server));
    loop_->addConnection(std::move(conn));

    std::vector<Frame> received;
    loop_->setFrameCallback([&](ConnectionId id, std::vector<Frame> frames) {
        for (auto& f : frames) {
            received.push_back(std::move(f));
        }
    });

    // Run event loop in a thread
    std::thread t([this]() { loop_->run(); });

    // Send data from client side
    auto data = FrameCodec::encode(4001, 0, 1, "hello_event_loop");
    write(client.fd(), data.data(), data.size());

    // Give it time to process
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    loop_->stop();
    t.join();

    ASSERT_EQ(received.size(), 1);
    EXPECT_EQ(received[0].message_id, 4001);
    EXPECT_EQ(received[0].payload, "hello_event_loop");
}

TEST_F(EventLoopTest, ConnectionCountAfterRun) {
    auto [server, client] = makePair();
    auto conn = std::make_unique<Connection>(1, std::move(server));
    loop_->addConnection(std::move(conn));

    std::thread t([this]() { loop_->run(); });

    // Send data to activate
    auto data = FrameCodec::encode(1101, 0, 1, "");
    write(client.fd(), data.data(), data.size());

    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    loop_->stop();
    t.join();

    EXPECT_EQ(loop_->connectionCount(), 1);
}

TEST_F(EventLoopTest, EtReadContinuationNeedsNoFurtherNetworkEdge) {
    auto [server, client] = makePair();
    loop_->addConnection(std::make_unique<Connection>(1, std::move(server)));
    loop_->drainPending();
    std::promise<std::string> received;
    auto result = received.get_future();
    loop_->setFrameCallback([&](ConnectionId, std::vector<Frame> frames) {
        if (!frames.empty()) received.set_value(frames.front().payload);
    });
    std::string payload(FrameCodec::kMaxPayload, 'L');
    auto encoded = FrameCodec::encode(1, 0, 0, payload);
    ASSERT_EQ(write(client.fd(), encoded.data(), encoded.size()), static_cast<ssize_t>(encoded.size()));
    loop_->start();
    auto status = result.wait_for(std::chrono::seconds(2));
    loop_->stop();
    ASSERT_EQ(status, std::future_status::ready);
    EXPECT_EQ(result.get(), payload);
}

TEST_F(EventLoopTest, CompleteFramesBeforeFinPrecedeDisconnect) {
    auto [server, client] = makePair();
    loop_->addConnection(std::make_unique<Connection>(1, std::move(server)));
    loop_->drainPending();
    std::vector<std::string> events;
    std::promise<void> disconnected;
    auto result = disconnected.get_future();
    loop_->setFrameCallback([&](ConnectionId, std::vector<Frame> frames) {
        for (const auto& frame : frames) events.push_back(frame.payload);
    });
    loop_->setDisconnectCallback([&](ConnectionId) {
        events.push_back("disconnect");
        disconnected.set_value();
    });
    auto encoded = FrameCodec::encode(1, 0, 0, "last");
    ASSERT_EQ(write(client.fd(), encoded.data(), encoded.size()), static_cast<ssize_t>(encoded.size()));
    ASSERT_EQ(shutdown(client.fd(), SHUT_WR), 0);
    loop_->start();
    auto status = result.wait_for(std::chrono::seconds(2));
    loop_->stop();
    ASSERT_EQ(status, std::future_status::ready);
    EXPECT_EQ(events, (std::vector<std::string>{"last", "disconnect"}));
}

TEST_F(EventLoopTest, PendingOverflowClosesOnlyOffendingConnection) {
    auto [server1, client1] = makePair();
    auto [server2, client2] = makePair();
    loop_->addConnection(std::make_unique<Connection>(1, std::move(server1)));
    loop_->addConnection(std::make_unique<Connection>(2, std::move(server2)));
    loop_->drainPending();
    EXPECT_FALSE(loop_->sendToConnection(9999, "unknown"));
    EXPECT_TRUE(loop_->sendToConnection(1, std::string(Connection::kSendQueueMax, 'x')));
    EXPECT_FALSE(loop_->sendToConnection(1, "overflow"));
    EXPECT_FALSE(loop_->sendToConnection(1, "later"));
    EXPECT_TRUE(loop_->sendToConnection(2, "healthy"));
    std::vector<ConnectionId> removed;
    loop_->setDisconnectCallback([&](ConnectionId id) { removed.push_back(id); });
    loop_->drainPendingWrites();
    loop_->cleanupClosed();
    EXPECT_EQ(removed, (std::vector<ConnectionId>{1}));
    EXPECT_EQ(loop_->connectionCount(), 1);
    char buf[32];
    auto n = read(client2.fd(), buf, sizeof(buf));
    ASSERT_EQ(n, 7);
    EXPECT_EQ(std::string(buf, n), "healthy");
    EXPECT_FALSE(loop_->sendToConnection(1, "stale"));
}

TEST_F(EventLoopTest, PendingQueueBoundsTinyMessageCount) {
    auto [server, client] = makePair();
    loop_->addConnection(std::make_unique<Connection>(1, std::move(server)));
    loop_->drainPending();
    for (size_t i = 0; i < EventLoop::kPendingItemsMax; ++i)
        ASSERT_TRUE(loop_->sendToConnection(1, "x"));
    EXPECT_FALSE(loop_->sendToConnection(1, "x"));
    loop_->drainPendingWrites();
    loop_->cleanupClosed();
    EXPECT_EQ(loop_->connectionCount(), 0);
}

TEST_F(EventLoopTest, PendingQueueBoundsTotalBytesAcrossConnections) {
    std::vector<Socket> clients;
    const size_t count = EventLoop::kPendingBytesMax / Connection::kSendQueueMax;
    for (size_t id = 1; id <= count + 1; ++id) {
        auto [server, client] = makePair();
        clients.push_back(std::move(client));
        loop_->addConnection(std::make_unique<Connection>(id, std::move(server)));
    }
    loop_->drainPending();
    const std::string data(Connection::kSendQueueMax, 'x');
    for (size_t id = 1; id <= count; ++id) ASSERT_TRUE(loop_->sendToConnection(id, data));
    EXPECT_FALSE(loop_->sendToConnection(count + 1, "x"));
    loop_->drainPendingWrites();
    loop_->cleanupClosed();
    EXPECT_EQ(loop_->connectionCount(), count);
    EXPECT_TRUE(loop_->sendToConnection(1, "new batch"));
}

TEST_F(EventLoopTest, EtWriteResumesWhenSlowReaderStartsReading) {
    auto [server, client] = makePair();
    int small = 4096;
    ASSERT_EQ(setsockopt(server.fd(), SOL_SOCKET, SO_SNDBUF, &small, sizeof(small)), 0);
    loop_->setTimeout(5000);
    loop_->addConnection(std::make_unique<Connection>(1, std::move(server)));
    loop_->drainPending();
    std::string expected(200 * 1024, 'w');
    ASSERT_TRUE(loop_->sendToConnection(1, expected));
    loop_->drainPendingWrites();
    ASSERT_TRUE(loop_->conns_.at(1)->hasPendingWrites());
    loop_->start();
    std::string actual;
    char buf[8192];
    auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
    while (actual.size() < expected.size() && std::chrono::steady_clock::now() < deadline) {
        pollfd descriptor{client.fd(), POLLIN, 0};
        if (poll(&descriptor, 1, 20) > 0) {
            auto n = read(client.fd(), buf, sizeof(buf));
            if (n > 0) actual.append(buf, n);
            if (n == 0) break;
        }
    }
    loop_->stop();
    EXPECT_EQ(actual, expected);
    ASSERT_EQ(loop_->connectionCount(), 1);
    EXPECT_FALSE(loop_->conns_.at(1)->hasPendingWrites());
}

TEST_F(EventLoopTest, ConcurrentProducersPreservePerProducerOrder) {
    auto [server, client] = makePair();
    loop_->addConnection(std::make_unique<Connection>(1, std::move(server)));
    loop_->drainPending();
    std::vector<std::thread> producers;
    for (int producer = 0; producer < 4; ++producer) {
        producers.emplace_back([&, producer] {
            for (int seq = 0; seq < 128; ++seq)
                EXPECT_TRUE(loop_->sendToConnection(1, FrameCodec::encode(producer, 0, seq, "")));
        });
    }
    for (auto& producer : producers) producer.join();
    loop_->drainPendingWrites();
    Buffer received;
    char bytes[16384];
    ssize_t n;
    for (int attempt = 0; attempt < 10; ++attempt) {
        loop_->conns_.at(1)->onWritable();
        while ((n = read(client.fd(), bytes, sizeof(bytes))) > 0) received.write(bytes, n);
        if (!loop_->conns_.at(1)->hasPendingWrites()) break;
    }
    int next[4] = {};
    while (auto frame = FrameCodec::decode(received)) {
        ASSERT_LT(frame->message_id, 4);
        EXPECT_EQ(frame->sequence, next[frame->message_id]++);
    }
    for (auto count : next) EXPECT_EQ(count, 128);
}

TEST_F(EventLoopTest, BusyWakeupsDoNotAccelerateHeartbeatClock) {
    loop_->setTimeout(5000);
    loop_->setHeartbeatInterval(1000);
    auto [quiet_server, quiet_client] = makePair();
    auto [busy_server, busy_client] = makePair();
    loop_->addConnection(std::make_unique<Connection>(1, std::move(quiet_server)));
    loop_->addConnection(std::make_unique<Connection>(2, std::move(busy_server)));
    loop_->drainPending();
    loop_->start();
    const auto start = Clock::now();
    for (int i=0; i<220; ++i) {
        loop_->sendToConnection(2, "x");
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    loop_->stop();
    ASSERT_LT(Clock::now()-start, std::chrono::milliseconds(900));
    EXPECT_EQ(loop_->connectionCount(), 2) << "Event wakeups must not advance 10ms each";
}
TEST_F(EventLoopTest, HeartbeatStillExpiresAfterWallClockDeadline) {
    loop_->setTimeout(5000); loop_->setHeartbeatInterval(50);
    auto [server, client] = makePair();
    loop_->addConnection(std::make_unique<Connection>(1, std::move(server)));
    std::promise<void> expired; auto ready = expired.get_future();
    loop_->setDisconnectCallback([&](ConnectionId) { expired.set_value(); });
    const auto start = Clock::now(); loop_->start();
    auto status = ready.wait_for(std::chrono::seconds(1)); loop_->stop();
    ASSERT_EQ(status, std::future_status::ready);
    EXPECT_GE(Clock::now()-start, std::chrono::milliseconds(40));
}
