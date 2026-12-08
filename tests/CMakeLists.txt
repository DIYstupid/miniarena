# ============================================================
# GoogleTest Setup
# ============================================================

find_package(GTest REQUIRED)
add_library(gtest_main ALIAS GTest::gtest_main)

# ============================================================
# Test Executables
# ============================================================

# Proto test
add_executable(test_proto
    test_proto.cpp
)
target_link_libraries(test_proto PRIVATE
    miniarena_proto
    gtest_main
)
add_test(NAME Proto COMMAND test_proto)

# Socket test
add_executable(test_socket
    test_socket.cpp
)
target_link_libraries(test_socket PRIVATE
    miniarena_network
    gtest_main
)
add_test(NAME Socket COMMAND test_socket)

# Buffer test
add_executable(test_buffer
    test_buffer.cpp
)
target_link_libraries(test_buffer PRIVATE
    miniarena_network
    gtest_main
)
add_test(NAME Buffer COMMAND test_buffer)

# FrameCodec test
add_executable(test_frame_codec
    test_frame_codec.cpp
)
target_link_libraries(test_frame_codec PRIVATE
    miniarena_network
    gtest_main
)
add_test(NAME FrameCodec COMMAND test_frame_codec)

# TimerWheel test
add_executable(test_timer_wheel
    test_timer_wheel.cpp
)
target_link_libraries(test_timer_wheel PRIVATE
    miniarena_network
    gtest_main
)
add_test(NAME TimerWheel COMMAND test_timer_wheel)

# Connection test
add_executable(test_connection
    test_connection.cpp
)
target_link_libraries(test_connection PRIVATE
    miniarena_network
    gtest_main
)
add_test(NAME Connection COMMAND test_connection)

# EventLoop test
add_executable(test_event_loop
    test_event_loop.cpp
)
target_link_libraries(test_event_loop PRIVATE
    miniarena_network
    gtest_main
)
add_test(NAME EventLoop COMMAND test_event_loop)

# Integration test
add_executable(test_integration
    test_integration.cpp
)
target_link_libraries(test_integration PRIVATE
    miniarena_network
    gtest_main
)
add_test(NAME Integration COMMAND test_integration)

# Smoke test (1000 connections)
add_executable(smoke_1000
    smoke_1000.cpp
)
target_link_libraries(smoke_1000 PRIVATE
    miniarena_network
)

# Redis client test
add_executable(test_redis_client
    test_redis_client.cpp
)
target_link_libraries(test_redis_client PRIVATE
    miniarena_storage
    gtest_main
)
add_test(NAME RedisClient COMMAND test_redis_client)

# MySQL client test
add_executable(test_mysql_client
    test_mysql_client.cpp
)
target_link_libraries(test_mysql_client PRIVATE
    miniarena_storage
    gtest_main
)
add_test(NAME MysqlClient COMMAND test_mysql_client)

# Session manager test
add_executable(test_session_manager
    test_session_manager.cpp
)
target_link_libraries(test_session_manager PRIVATE
    miniarena_game
    gtest_main
)
add_test(NAME SessionManager COMMAND test_session_manager)

# Room test
add_executable(test_room
    test_room.cpp
)
target_link_libraries(test_room PRIVATE
    miniarena_game
    gtest_main
)
add_test(NAME Room COMMAND test_room)

# Match manager test
add_executable(test_match_manager
    test_match_manager.cpp
)
target_link_libraries(test_match_manager PRIVATE
    miniarena_game
    gtest_main
)
add_test(NAME MatchManager COMMAND test_match_manager)

# P4 tests
add_executable(test_command_queue
    test_command_queue.cpp
)
target_link_libraries(test_command_queue PRIVATE miniarena_game gtest_main)
add_test(NAME CommandQueue COMMAND test_command_queue)

add_executable(test_tick_engine
    test_tick_engine.cpp
)
target_link_libraries(test_tick_engine PRIVATE miniarena_game gtest_main)
add_test(NAME TickEngine COMMAND test_tick_engine)

add_executable(test_aoi_grid
    test_aoi_grid.cpp
)
target_link_libraries(test_aoi_grid PRIVATE miniarena_game gtest_main)
add_test(NAME AoiGrid COMMAND test_aoi_grid)

add_executable(test_broadcaster
    test_broadcaster.cpp
)
target_link_libraries(test_broadcaster PRIVATE miniarena_game gtest_main)
add_test(NAME Broadcaster COMMAND test_broadcaster)

# Storage suites modify data and require dedicated local test services.
set_tests_properties(RedisClient MysqlClient SessionManager MatchManager
    PROPERTIES LABELS "external_storage" RUN_SERIAL TRUE TIMEOUT 60)
set_tests_properties(Proto Socket Buffer FrameCodec TimerWheel Connection
    EventLoop Integration Room CommandQueue TickEngine AoiGrid Broadcaster
    PROPERTIES LABELS "local" TIMEOUT 30)

add_executable(test_thread_lifecycle test_thread_lifecycle.cpp)
target_link_libraries(test_thread_lifecycle PRIVATE miniarena_game gtest_main)
add_test(NAME ThreadLifecycle COMMAND test_thread_lifecycle)
set_tests_properties(ThreadLifecycle PROPERTIES LABELS "local;concurrency" TIMEOUT 20)

add_executable(test_logic_worker test_logic_worker.cpp)
target_link_libraries(test_logic_worker PRIVATE miniarena_game gtest_main)
add_test(NAME WorkerSimulation COMMAND test_logic_worker)
set_tests_properties(WorkerSimulation PROPERTIES LABELS "local;concurrency" TIMEOUT 20)

add_executable(test_reconnect test_reconnect.cpp)
target_link_libraries(test_reconnect PRIVATE miniarena_game gtest_main)
add_test(NAME Reconnect COMMAND test_reconnect)
set_tests_properties(Reconnect PROPERTIES LABELS "local;concurrency" TIMEOUT 20)

add_executable(test_settlement test_settlement.cpp)
target_link_libraries(test_settlement PRIVATE miniarena_game gtest_main)
add_test(NAME Settlement COMMAND test_settlement)
set_tests_properties(Settlement PROPERTIES LABELS "local;concurrency" TIMEOUT 20)

add_executable(test_settlement_mysql test_settlement_mysql.cpp)
target_link_libraries(test_settlement_mysql PRIVATE miniarena_storage gtest_main Threads::Threads)
add_test(NAME SettlementMysql COMMAND test_settlement_mysql)
set_tests_properties(SettlementMysql PROPERTIES LABELS "external_storage" RUN_SERIAL TRUE TIMEOUT 60)

add_executable(test_team_pvp test_team_pvp.cpp)
target_link_libraries(test_team_pvp PRIVATE miniarena_game gtest_main)
add_test(NAME TeamPvp COMMAND test_team_pvp)
set_tests_properties(TeamPvp PROPERTIES LABELS "local;concurrency" TIMEOUT 20)

add_executable(test_coop_pve test_coop_pve.cpp)
target_link_libraries(test_coop_pve PRIVATE miniarena_game gtest_main)
add_test(NAME CoopPve COMMAND test_coop_pve)
set_tests_properties(CoopPve PROPERTIES LABELS "local;concurrency" TIMEOUT 20)
