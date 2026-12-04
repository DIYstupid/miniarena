#include "connection.h"

#include <spdlog/spdlog.h>
#include <sys/socket.h>
#include <algorithm>
#include <cerrno>

namespace miniarena {

Connection::Connection(ConnectionId id, Socket sock)
    : id_(id)
    , sock_(std::move(sock))
    , recv_buf_(4096)
    , send_buf_(4096) {
    last_active_ms_ = std::chrono::duration_cast<Milliseconds>(
        Clock::now().time_since_epoch()).count();
}

std::vector<Frame> Connection::onReadable() {
    std::vector<Frame> frames;

    if (state_ == ConnectionState::CLOSING || state_ == ConnectionState::CLOSED)
        return frames;
    read_continuation_ = false;
    // ET requires draining to EAGAIN. Yield after a budget, with explicit owner
    // rescheduling, so one continuously writing peer cannot monopolize the loop.
    size_t consumed = 0;
    char chunk[4096];
    while (consumed < kReadBudget) {
        ssize_t n = ::recv(sock_.fd(), chunk,
                           std::min(sizeof(chunk), kReadBudget - consumed), 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno != EAGAIN && errno != EWOULDBLOCK) close();
            return frames;
        }
        if (n == 0) { close(); return frames; }
        consumed += static_cast<size_t>(n);
        recv_buf_.write(chunk, n);
        updateActive();
        while (recv_buf_.readable() >= FrameCodec::kHeaderSize) {
            try {
                auto frame = FrameCodec::decode(recv_buf_);
                if (!frame) break;
                frames.push_back(std::move(*frame));
            } catch (const std::runtime_error& e) {
                // A corrupt length has no safe resynchronization point.
                spdlog::warn("conn {}: decode error: {}", id_, e.what());
                recordIllegal();
                close();
                return frames;
            }
        }
    }
    read_continuation_ = true;
    return frames;
}

void Connection::onWritable() {
    if (state_ == ConnectionState::CLOSING || state_ == ConnectionState::CLOSED) return;
    while (send_buf_.readable() > 0) {
        // Do not let a reset peer terminate the process with SIGPIPE.
        ssize_t n = ::send(sock_.fd(), send_buf_.readPtr(), send_buf_.readable(), MSG_NOSIGNAL);
        if (n > 0) { send_buf_.skip(static_cast<size_t>(n)); continue; }
        if (n < 0 && errno == EINTR) continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) return;
        close();
        return;
    }
}

void Connection::sendFrame(uint32_t msg_id, uint16_t flags,
                            uint64_t seq, std::string_view payload) {
    if (state_ != ConnectionState::CONNECTED &&
        state_ != ConnectionState::ACTIVE) {
        return;
    }

    try {
        auto data = FrameCodec::encode(msg_id, flags, seq, payload);
        if (send_buf_.readable() + data.size() > kSendQueueMax) {
            spdlog::warn("conn {}: send queue full, closing", id_);
            close();
            return;
        }
        send_buf_.write(data.data(), data.size());
    } catch (const std::runtime_error& e) {
        spdlog::warn("conn {}: encode error: {}", id_, e.what());
    }
}

void Connection::sendRaw(std::string_view data) {
    if (state_ != ConnectionState::CONNECTED &&
        state_ != ConnectionState::ACTIVE) {
        return;
    }
    if (send_buf_.readable() + data.size() > kSendQueueMax) {
        spdlog::warn("conn {}: send queue full, closing", id_);
        close();
        return;
    }
    send_buf_.write(data.data(), data.size());
}
bool Connection::sendQueueFull() const noexcept {
    return send_buf_.readable() >= kSendQueueMax;
}

bool Connection::hasPendingWrites() const noexcept {
    return send_buf_.readable() > 0;
}

void Connection::updateActive() {
    if (state_ == ConnectionState::CLOSING || state_ == ConnectionState::CLOSED) return;
    last_active_ms_ = std::chrono::duration_cast<Milliseconds>(
        Clock::now().time_since_epoch()).count();
    state_ = ConnectionState::ACTIVE;
}

bool Connection::isTimeout(uint64_t now_ms, uint64_t timeout_ms) const {
    return now_ms - last_active_ms_ > timeout_ms;
}

void Connection::recordIllegal() {
    ++illegal_count_;
}

bool Connection::isBanned() const noexcept {
    return illegal_count_ >= kMaxIllegalCount;
}

bool Connection::rateLimitExceeded(uint32_t max_per_sec) {
    uint64_t now_ms = std::chrono::duration_cast<Milliseconds>(
        Clock::now().time_since_epoch()).count();

    if (now_ms - rate_window_start_ms_ >= 1000) {
        // New window
        rate_window_start_ms_ = now_ms;
        msg_count_ = 1;
        return false;
    }

    ++msg_count_;
    return msg_count_ > max_per_sec;
}
void Connection::close() {
    if (state_ == ConnectionState::CLOSED || state_ == ConnectionState::CLOSING) {
        return;
    }
    state_ = ConnectionState::CLOSING;
    send_buf_.reset();
    recv_buf_.reset();
    read_continuation_ = false;
}

bool Connection::shouldCleanup() const noexcept {
    // close() is abortive: errors/slow peers must not wait on a send queue.
    return state_ == ConnectionState::CLOSING && send_buf_.readable() == 0;
}

}  // namespace miniarena
