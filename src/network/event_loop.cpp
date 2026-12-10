#include "event_loop.h"

#include <sys/eventfd.h>
#include <unistd.h>
#include <cstring>
#include <spdlog/spdlog.h>

namespace miniarena {

EventLoop::EventLoop() {
    epfd_ = epoll_create1(EPOLL_CLOEXEC);
    if (epfd_ < 0) {
        throw std::runtime_error(std::string("epoll_create1 failed: ") + strerror(errno));
    }

    wake_fd_ = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
    if (wake_fd_ < 0) {
        close(epfd_);
        throw std::runtime_error(std::string("eventfd failed: ") + strerror(errno));
    }

    // Register wake_fd for reading
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET;
    ev.data.fd = wake_fd_;
    if (epoll_ctl(epfd_, EPOLL_CTL_ADD, wake_fd_, &ev) < 0) {
        close(wake_fd_);
        close(epfd_);
        throw std::runtime_error(std::string("epoll_ctl wake_fd failed: ") + strerror(errno));
    }
}

EventLoop::~EventLoop() {
    stop();
    conns_.clear();
    if (wake_fd_ >= 0) close(wake_fd_);
    if (epfd_ >= 0) close(epfd_);
}

void EventLoop::addConnection(std::unique_ptr<Connection> conn) {
    {
        std::lock_guard<std::mutex> lock(pending_mtx_);
        pending_conns_.push(std::move(conn));
    }
    wake();
}

void EventLoop::addConnectionImpl(std::unique_ptr<Connection> conn) {
    int fd = conn->fd();
    ConnectionId id = conn->id();

    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET | EPOLLRDHUP;
    ev.data.fd = fd;
    if (epoll_ctl(epfd_, EPOLL_CTL_ADD, fd, &ev) < 0) {
        spdlog::error("epoll_ctl ADD fd {} failed: {}", fd, strerror(errno));
        conn->close();
        return;
    }

    fd_to_id_[fd] = id;

    timer_wheel_.add(id, heartbeat_ms_, [this](ConnectionId cid) {
        auto it = conns_.find(cid);
        if (it != conns_.end()) {
            spdlog::debug("conn {}: heartbeat timeout", cid);
            closeConnection(cid);
        }
    });

    spdlog::debug("conn {}: added to event loop (fd={})", id, fd);
    conns_[id] = std::move(conn);
    std::lock_guard lock(pending_writes_mtx_);
    pending_bytes_by_conn_.emplace(id, 0);
}

void EventLoop::drainPending() {
    std::unique_lock<std::mutex> lock(pending_mtx_);
    while (!pending_conns_.empty()) {
        auto conn = std::move(pending_conns_.front());
        pending_conns_.pop();
        lock.unlock();
        addConnectionImpl(std::move(conn));
        lock.lock();
    }
}

void EventLoop::drainPendingWrites() {
    std::queue<PendingWrite> batch;
    std::unordered_set<ConnectionId> closes;
    {
        std::lock_guard lock(pending_writes_mtx_);
        batch.swap(pending_writes_);
        closes.swap(overflow_closes_);
        pending_bytes_ = 0;
        for (auto& [id, bytes] : pending_bytes_by_conn_) bytes = 0;
        for (auto id : closes) pending_bytes_by_conn_.erase(id);
    }
    // A bounded snapshot prevents concurrent producers starving socket events.
    for (auto id : closes) closeConnection(id);
    while (!batch.empty()) {
        auto [id, data] = std::move(batch.front());
        batch.pop();
        auto it = conns_.find(id);
        if (it != conns_.end()) {
            it->second->sendRaw(data);
            it->second->onWritable();
            if (it->second->hasPendingWrites()) enableWrite(id);
            else disableWrite(id);
        }
    }
}

void EventLoop::closeConnection(ConnectionId id) {
    auto it = conns_.find(id);
    if (it == conns_.end()) return;

    it->second->close();
    timer_wheel_.remove(id);
    std::lock_guard lock(pending_writes_mtx_);
    pending_bytes_by_conn_.erase(id);
}

bool EventLoop::sendToConnection(ConnectionId id, const std::string& data) {
    bool accepted = false;
    {
        std::lock_guard lock(pending_writes_mtx_);
        auto it = pending_bytes_by_conn_.find(id);
        if (it == pending_bytes_by_conn_.end() || overflow_closes_.contains(id)) return false;
        if (data.empty()) return true;
        if (data.size() > Connection::kSendQueueMax - it->second ||
            data.size() > kPendingBytesMax - pending_bytes_ ||
            pending_writes_.size() >= kPendingItemsMax) {
            overflow_closes_.insert(id);
        } else {
            pending_writes_.emplace(id, data);
            pending_bytes_ += data.size();
            it->second += data.size();
            accepted = true;
        }
    }
    wake();
    return accepted;
}
void EventLoop::enableRead(ConnectionId id) {
    auto it = conns_.find(id);
    if (it == conns_.end()) return;

    int fd = it->second->fd();
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET | EPOLLRDHUP;
    ev.data.fd = fd;
    epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev);
}

void EventLoop::enableWrite(ConnectionId id) {
    auto it = conns_.find(id);
    if (it == conns_.end()) return;

    int fd = it->second->fd();
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLOUT | EPOLLET | EPOLLRDHUP;
    ev.data.fd = fd;
    epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev);
}

void EventLoop::disableWrite(ConnectionId id) {
    auto it = conns_.find(id);
    if (it == conns_.end()) return;

    int fd = it->second->fd();
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET | EPOLLRDHUP;
    ev.data.fd = fd;
    epoll_ctl(epfd_, EPOLL_CTL_MOD, fd, &ev);
}

void EventLoop::run() {
    running_ = true;
    runLoop();
}

void EventLoop::start() {
    if (thread_.joinable()) throw std::logic_error("EventLoop already started");
    running_ = true;
    try { thread_ = std::thread(&EventLoop::runLoop, this); }
    catch (...) { running_ = false; throw; }
}

void EventLoop::runLoop() {
    spdlog::info("EventLoop: starting");

    epoll_event events[kMaxEvents];
    auto last_timer_tick = Clock::now();

    while (running_) {
        int n = epoll_wait(epfd_, events, kMaxEvents,
                           read_continuations_.empty() ? static_cast<int>(TimerWheel::kTickMs) : 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            spdlog::error("epoll_wait error: {}", strerror(errno));
            break;
        }

        // epoll wakeups are work notifications, not 10ms clock ticks. Advance
        // elapsed time before adding/refreshing timers for this batch of events.
        const auto timer_now = Clock::now();
        while (timer_now - last_timer_tick >= Milliseconds(TimerWheel::kTickMs)) {
            last_timer_tick += Milliseconds(TimerWheel::kTickMs);
            timer_wheel_.tick();
        }
        drainPending();
        drainPendingWrites();
        handleEvents(events, n);

        uint64_t now_ms = std::chrono::duration_cast<Milliseconds>(
            Clock::now().time_since_epoch()).count();
        checkTimeouts(now_ms);
        cleanupClosed();
    }

    spdlog::info("EventLoop: stopped");
}

void EventLoop::handleEvents(const epoll_event* events, int n) {
    for (int i = 0; i < n; ++i) {
        int fd = events[i].data.fd;

        // Wake event
        if (fd == wake_fd_) {
            uint64_t val;
            while (read(wake_fd_, &val, sizeof(val)) > 0) {}
            continue;
        }

        auto id_it = fd_to_id_.find(fd);
        if (id_it == fd_to_id_.end()) continue;

        ConnectionId id = id_it->second;
        auto conn_it = conns_.find(id);
        if (conn_it == conns_.end()) continue;

        auto& conn = conn_it->second;

        if (events[i].events & (EPOLLIN | EPOLLERR | EPOLLHUP | EPOLLRDHUP))
            read_continuations_.insert(id);
        if (events[i].events & EPOLLERR) closeConnection(id);

        // Writable
        if (events[i].events & EPOLLOUT) {
            conn->onWritable();

            // If in CLOSING and all data flushed
            if (conn->shouldCleanup()) {
                disableWrite(id);
            }

            // Disable EPOLLOUT if no more pending writes
            if (!conn->hasPendingWrites()) {
                disableWrite(id);
            }
        }
    }
    auto ready = std::move(read_continuations_);
    read_continuations_.clear();
    for (auto id : ready) {
        auto it = conns_.find(id);
        if (it == conns_.end()) continue;
        auto& conn = it->second;
        auto frames = conn->onReadable();
        // Deliver complete frames received before EOF before disconnect callback.
        if (!frames.empty() && frame_cb_) frame_cb_(id, std::move(frames));
        if (conn->shouldCleanup()) closeConnection(id);
        else {
            timer_wheel_.refresh(id, heartbeat_ms_);
            if (conn->needsReadContinuation()) read_continuations_.insert(id);
        }
    }

}

void EventLoop::checkTimeouts(uint64_t now_ms) {
    // Check if any active connection has exceeded the timeout
    for (auto it = conns_.begin(); it != conns_.end(); ) {
        auto& conn = it->second;
        if (conn->state() == ConnectionState::ACTIVE ||
            conn->state() == ConnectionState::CONNECTED) {
            if (conn->isTimeout(now_ms, timeout_ms_)) {
                spdlog::debug("conn {}: idle timeout", conn->id());
                closeConnection(conn->id());
            }
        }
        ++it;
    }
}

void EventLoop::cleanupClosed() {
    // Remove connections in CLOSED state with no pending writes
    for (auto it = conns_.begin(); it != conns_.end(); ) {
        auto& conn = it->second;
        if (conn->shouldCleanup()) {
            int fd = conn->fd();
            ConnectionId cid = conn->id();
            spdlog::debug("conn {}: cleanup", cid);
            if (disconnect_cb_) disconnect_cb_(cid);
            epoll_ctl(epfd_, EPOLL_CTL_DEL, fd, nullptr);
            fd_to_id_.erase(fd);
            timer_wheel_.remove(cid);
            read_continuations_.erase(cid);
            {
                std::lock_guard lock(pending_writes_mtx_);
                pending_bytes_by_conn_.erase(cid);
                overflow_closes_.erase(cid);
            }
            it = conns_.erase(it);
        } else {
            ++it;
        }
    }
}

void EventLoop::stop() {
    running_ = false;
    wake();
    if (thread_.joinable()) thread_.join();
}

void EventLoop::wake() {
    uint64_t val = 1;
    ssize_t n = write(wake_fd_, &val, sizeof(val));
    (void)n;  // ignore short write
}

size_t EventLoop::connectionCount() const noexcept {
    return conns_.size();
}

}  // namespace miniarena
