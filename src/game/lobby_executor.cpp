#include "lobby_executor.h"
#include <stdexcept>
#include <spdlog/spdlog.h>

namespace miniarena {
namespace {
void invokeSafely(const LobbyExecutor::Task& task) {
    try { if (task) task(); }
    catch (const std::exception& e) { spdlog::error("Lobby task failed: {}", e.what()); }
    catch (...) { spdlog::error("Lobby task failed: unknown exception"); }
}
}
LobbyExecutor::~LobbyExecutor() { stop(); }
void LobbyExecutor::start(std::chrono::milliseconds interval, Task periodic) {
    if (interval.count() <= 0) throw std::invalid_argument("Lobby interval must be positive");
    std::lock_guard lock(mutex_);
    if (thread_.joinable()) throw std::logic_error("Lobby already started");
    accepting_ = true;
    try { thread_ = std::thread(&LobbyExecutor::run, this, interval, std::move(periodic)); }
    catch (...) { accepting_ = false; throw; }
}
bool LobbyExecutor::post(Task task) {
    std::lock_guard lock(mutex_);
    if (!accepting_) return false;
    tasks_.push(std::move(task));
    cv_.notify_one();
    return true;
}
void LobbyExecutor::stop() {
    { std::lock_guard lock(mutex_); accepting_ = false; }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
}
void LobbyExecutor::run(std::chrono::milliseconds interval, Task periodic) {
    auto deadline = std::chrono::steady_clock::now() + interval;
    std::unique_lock lock(mutex_);
    for (;;) {
        cv_.wait_until(lock, deadline, [this] { return !accepting_ || !tasks_.empty(); });
        if (!accepting_ && tasks_.empty()) break;
        // Check timers between tasks so sustained input does not starve matching.
        if (accepting_ && std::chrono::steady_clock::now() >= deadline) {
            lock.unlock();
            invokeSafely(periodic);
            lock.lock();
            deadline = std::chrono::steady_clock::now() + interval;
        }
        if (!tasks_.empty()) {
            auto task = std::move(tasks_.front());
            tasks_.pop();
            lock.unlock();
            invokeSafely(task);
            lock.lock();
        }
    }
}
}
