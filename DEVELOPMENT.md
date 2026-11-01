# MiniArena implementation status

Updated: 2026-11-01 (Asia/Hong_Kong)

## Active workspace

- Linux: `/home/gary/projects/miniarena`, Ubuntu 24.04 / WSL2.
- Branch: `improve/server-baseline`, starting at `e178e5b`.
- The Windows checkout at `D:\code\forwork\miniarena` is unchanged.
- Stages 1 and 2 are recorded in a local milestone commit; no remote push has been made.

## Stage 1: build baseline and room transitions

Completed:

- Installed C++ build dependencies in WSL and compiled the server and all test targets.
- Replaced the hardcoded `/usr/src/googletest` source paths with `find_package(GTest)`.
- Labeled tests as `local` and `external_storage`; storage suites run serially.
- Repeated entry into a waiting room preserves the existing member's ready state,
  including when the room is full.
- Battle start now requires a full, ready room and returns whether it actually
  transitioned to RUNNING. The ready handler starts the battle worker only on success.
- The current protocol has no loading acknowledgement: a full ready room can
  transition through LOADING to RUNNING in the ready handler.
- Removed players during LOADING prevent the room from starting under capacity.
- Late ready requests cannot mutate RUNNING/SETTLING rooms; destroy resets the ready count.

Evidence:

- Three new tests failed against the original room implementation before the fixes:
  `ReenterDoesNotResetReadyFlag`, `ExistingMemberCanReenterFullWaitingRoom`,
  `PlayerLeavingDuringLoadingPreventsStart`.
- Added two more tests for the actual ready/start flow and an underfilled room.
- After fixes: 13/13 local CTest entries passed, including all 14 room test cases.
- `Integration` currently covers the network stack, not a full game session.
- MySQL/Redis suites, full server startup, sanitizers and performance figures have
  NOT been validated in this stage. Historical README numbers remain unverified.

## Reproduce

Inside Ubuntu:

```bash
sudo apt update
sudo apt install -y build-essential cmake ninja-build git pkg-config \
  protobuf-compiler libprotobuf-dev libspdlog-dev libgtest-dev \
  libmysqlclient-dev libhiredis-dev
cd ~/projects/miniarena
cmake -S . -B build/dev -G Ninja -DCMAKE_BUILD_TYPE=Debug
cmake --build build/dev -j 4
ctest --test-dir build/dev -L local --output-on-failure
```

The four `external_storage` suites require dedicated disposable MySQL/Redis
instances. Existing tests contain cleanup statements and must not be run against
production or shared application data. Installing client libraries does not
start database servers.

## Stage 2: serialized business ownership and joined threads

Completed:

- `LobbyExecutor` owns business execution. IO threads enqueue decoded frames and
  disconnect events; periodic matchmaking and expiry run on this same thread.
- Battle notifications return through the lobby queue before looking up a Session.
  Session/room/worker-routing maps are no longer accessed directly from IO or
  battle threads in the GameServer path. This is an ownership contract, not
  internal thread safety of every manager API.
- EventLoop and LogicWorker have owned start/stop/join lifecycles. Removed detached
  threads, process-wide once flags, cross-thread roomCount reads and external
  calls to the worker's room-operation drain function.
- Worker room creation copies the room ID and player data; no queued Room pointer
  is retained. Callbacks are installed before worker startup.
- Shutdown stops and joins acceptor/IO producers, rejects new lobby work and drains
  already accepted tasks, joins workers, then destroys network objects. This is
  orderly thread shutdown, NOT durable/graceful completion of active matches or
  delivery of all pending network responses.
- Bind/listen now happen on the controller thread, so port conflicts propagate to
  the caller instead of terminating the process from an uncaught thread exception.
- Disconnect handling captures the previous battle state before marking the
  session disconnected. Full reconnect restoration is still a later stage.

Validation:

- Server and all test targets compile; 14/14 local CTest entries pass.
- New `ThreadLifecycle` entry contains 7 cases: four producers mutating owner-only
  room state; queued task exception; producer/stop race; timer/command ownership;
  30 rounds of immediate start/stop; queued room lifetime and worker callbacks;
  synchronous bind failure. All 7 pass in Debug, ASan and TSan.
- Default TSan execution fails before tests with `unexpected memory mapping` on
  this WSL setup. A process-local `setarch x86_64 -R` invocation passes. No global
  ASLR or kernel setting was changed.
- These are focused concurrency/lifetime tests; external-storage suites and full
  network login/battle/shutdown under database load are still unverified.

Reproduce focused sanitizer checks:

```bash
cmake -S . -B build/asan -G Ninja -DCMAKE_BUILD_TYPE=ASan
cmake --build build/asan --target test_thread_lifecycle -j 4
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 ctest --test-dir build/asan -R ThreadLifecycle --output-on-failure
cmake -S . -B build/tsan -G Ninja -DCMAKE_BUILD_TYPE=TSan
cmake --build build/tsan --target test_thread_lifecycle -j 4
TSAN_OPTIONS=halt_on_error=1 setarch x86_64 -R ctest --test-dir build/tsan -R ThreadLifecycle --output-on-failure
```

Remaining boundaries: synchronous database calls can block the lobby and delay
shutdown; queue bounds/backpressure, connection epochs, AOI isolation and durable
settlement are not implemented. Lifecycle methods are controller-thread APIs;
stop() must not be called from one of the object's own callbacks. Legacy external
EventLoop::run() remains for existing tests; production uses owned start().

## Next stages, in order

1. Stage 2 ownership/lifecycle work is implemented and tested as described above.
   Validate the full server path with isolated databases during end-to-end setup.
2. Correct ET read/write draining and bound cross-thread queues. Add large-frame,
   partial-write, peer-close and slow-reader tests.
3. Make simulation authoritative: one movement integration per player per Tick,
   valid finite inputs, room-local AOI and increasing Tick IDs. Verify isolation
   and invariance to input rate.
4. Separate connection state from game state; implement connection epochs,
   reconnect snapshots and real, idempotent battle settlement. Provision isolated
   storage and run full login/match/ready/battle/reconnect/settlement tests.
5. Add a small browser Canvas client and a WebSocket-to-TCP gateway. The gateway
   translates protocols only; gameplay authority stays in C++. Keep the existing
   Go bots on direct TCP for load tests.
6. Publish reproducible load profiles and fault scenarios, recording hardware,
   revision, build mode, input frequency, active rooms and measurement boundaries.

No browser client, gateway or performance optimization has been implemented yet.
