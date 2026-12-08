#include <spdlog/spdlog.h>
#include <csignal>
#include <iostream>
#include <cstdlib>
#include <charconv>
#include <stdexcept>
#include "game/game_server.h"

std::atomic<bool> g_running{true};

void signalHandler(int) {
    g_running = false;
}

int main() {
    spdlog::set_level(spdlog::level::warn);
    spdlog::info("MiniArena Server starting...");
    spdlog::info("Build: {} {}", __DATE__, __TIME__);

    signal(SIGINT, signalHandler);
    signal(SIGTERM, signalHandler);

    try {
        miniarena::GameConfig config;
        config.listen_port = 9000;
        config.io_threads = 4;
        config.match_room_size = 10;
        auto number = [](const char* key, uint64_t fallback, uint64_t maximum) {
            const char* raw = std::getenv(key); if (!raw) return fallback;
            std::string text(raw); uint64_t value = 0;
            auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
            if (error != std::errc{} || end != text.data() + text.size() || !value || value > maximum)
                throw std::invalid_argument(std::string("Invalid configuration: ") + key);
            return value;
        };
        config.listen_port = number("MINIARENA_PORT", config.listen_port, 65535);
        config.mysql_port = number("MINIARENA_MYSQL_PORT", config.mysql_port, 65535);
        config.redis_port = number("MINIARENA_REDIS_PORT", config.redis_port, 65535);
        config.battle_max_ticks = number("MINIARENA_BATTLE_TICKS", config.battle_max_ticks, 72000);
        if (const char* v = std::getenv("MINIARENA_MYSQL_USER")) config.mysql_user = v;
        if (const char* v = std::getenv("MINIARENA_MYSQL_PASS")) config.mysql_pass = v;
        if (const char* v = std::getenv("MINIARENA_MYSQL_DB")) config.mysql_db = v;
        miniarena::GameServer server(config);
        server.start();

        spdlog::info("MiniArena Server v0.1.0 running. Press Ctrl+C to stop.");

        while (g_running) {
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
        }

        spdlog::info("Shutting down...");
        server.stop();
    } catch (const std::exception& e) {
        spdlog::error("Fatal: {}", e.what());
        return 1;
    }

    spdlog::info("MiniArena Server stopped.");
    return 0;
}
