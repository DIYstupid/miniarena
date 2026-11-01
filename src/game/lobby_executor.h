#pragma once
#include <chrono>
#include <condition_variable>
#include <functional>
#include <mutex>
#include <queue>
#include <thread>

namespace miniarena {
// Lifecycle calls belong to the server controller. Tasks and periodic work
// execute on one owner thread. stop() rejects new work, drains accepted work,
// then joins; it must never be called from a task.
class LobbyExecutor {
public:
    using Task = std::function<void()>;
    ~LobbyExecutor();
    void start(std::chrono::milliseconds interval, Task periodic);
    bool post(Task task);
    void stop();
private:
    void run(std::chrono::milliseconds interval, Task periodic);
    std::mutex mutex_;
    std::condition_variable cv_;
    std::queue<Task> tasks_;
    bool accepting_ = false;
    std::thread thread_;
};
}
