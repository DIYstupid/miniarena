# MiniArena implementation status

Updated: 2026-12-07 (Asia/Hong_Kong)

## Active workspace

- Linux: `/home/gary/projects/miniarena`, Ubuntu 24.04 / WSL2.
- Branch: `improve/server-baseline`, starting at `e178e5b`.
- The Windows checkout at `D:\code\forwork\miniarena` is unchanged.
- Stages are completed with local Git milestone commits and numbered commit-body
  details. Stage 3 is commit `7334ec0`. Remote publication of this branch was
  requested with Stage 7; the actual push result is reported separately.

## Final product target (agreed 2026-12-04)

Build a room-based authoritative multiplayer server supporting both cooperative
PvE and team PvP. These are target capabilities, not claims of completed gameplay.

- PvP first: 2v2 arena, teams/spawns/respawn, kill score and time-limit result.
- PvE next: 2-4 players cooperating against enemy waves and a final boss;
  enemy elimination wins, party wipe or time limit loses.
- Share sessions, room lifecycle, fixed Tick simulation, movement/damage/death,
  state replication, reconnect and settlement. Only player entities own network
  sessions; enemies get their commands from server AI.
- Introduce room-specific GameMode rules and entity identity as gameplay is
  implemented. Each room owns its simulation/AOI; modes must not duplicate the
  networking stack. The current implementation still uses player-centric combat
  and the old default match size; these targets are not wired into matchmaking yet.
- Browser Canvas client with a WebSocket-to-TCP gateway for interactive demos;
  direct TCP Go bots for automation. C++ remains the gameplay authority.
- Reproducible load/stress/soak tests are part of final delivery for both multiplayer
  modes, including overload recovery and a measured capacity report (see below).
- Acceptance: run each multiplayer mode end to end, prove room isolation and
  input-rate-independent movement, restore a reconnecting player's snapshot,
  persist one settlement per match, and publish reproducible load/fault results.

## Final acceptance: load, stress and recovery testing (added 2026-12-07)

Pressure testing is a required deliverable of the final PvP/PvE project, not an
optional benchmark. This section is a plan; no capacity or performance result is
claimed until the corresponding workload is run and its raw evidence is saved.

Workloads:

- Separate idle connections/login bursts from active combat. Ramp concurrent PvP
  rooms and PvE rooms independently, then run a mixed workload. Report actual active
  players, input rates and PvE enemy/AI counts, not only connected sockets.
- Exercise movement, attacks, skills, AOI-dense fights, room creation/destruction,
  reconnect storms and simultaneous match settlement. Test direct TCP bots first;
  measure the browser gateway path separately once implemented.
- Inject slow readers, abrupt disconnects, malformed/over-rate inputs, database
  latency/unavailability and settlement retries. Drive the server beyond its
  sustainable capacity, then reduce load and measure recovery.
- Use configurable Go bots and repeatable scenarios/seeds. Plan at least a
  30-minute steady-load run and a 2-hour soak near the measured sustainable load,
  with warm-up excluded and cooldown/recovery observed. Repeat key runs three times.

Measurements and correctness checks:

- Offered vs achieved connections, commands and completed matches per second;
  success, rejection, disconnect and timeout counts must all be visible.
- Tick computation P50/P95/P99/max, scheduling delay, missed 50 ms deadlines and
  simulated-time drift. A fast Tick computation alone does not prove 20 Hz delivery.
- Client-observed command-to-state latency, reconnect-to-snapshot latency and
  settlement persistence latency (P50/P95/P99). Define timing endpoints and sample
  policy explicitly; timeouts and rejected work must not disappear from the report.
- CPU, RSS, socket count, network bandwidth, lobby/command/output queue lengths,
  pending settlements and database latency. Record generator utilization so a bot
  bottleneck is not mistaken for server capacity.
- Assert no cross-room state leakage, input-rate speedup, stale-epoch control or
  duplicate settlement/win counts. Check that completed rooms/connections are
  reclaimed and queues/memory return toward baseline after load is removed.

Deliverables and acceptance:

- Check in scenario configurations, launch/collection scripts and a report with
  hardware, OS/WSL or cloud configuration, network topology, dependency versions,
  Git revision, Release build flags, durations and raw-data locations.
- Establish explicit latency/error/queue budgets on the target host before the
  capacity sweep. Report the highest repeatably sustainable active workload within
  those budgets, the first saturation point and recovery behavior; do not choose
  budgets retrospectively to make a result pass or promise an unmeasured CCU figure.
- At supported load, no correctness violations or unexplained process crashes;
  steady-load queues must not grow continuously. Above capacity, demonstrate the
  documented rejection/disconnection policy and bounded resource behavior.
- Compare a baseline and one evidence-driven optimization under the same workload,
  including any latency/CPU/bandwidth tradeoffs. WSL development measurements and
  Tencent Cloud deployment measurements must be labeled separately.
- Full acceptance remains pending until the scripts, measurements, correctness
  checks and recovery evidence exist. Unit/sanitizer tests do not replace this work.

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
shutdown; lobby/command queue bounds, connection epochs, AOI isolation and durable
settlement are not implemented. Stage 3 below bounds network output queues only. Lifecycle methods are controller-thread APIs;
stop() must not be called from one of the object's own callbacks. Legacy external
EventLoop::run() remains for existing tests; production uses owned start().

## Stage 3: ET networking and bounded output

Completed (2026-12-04, local milestone commit):

- All client sockets use epoll ET from registration. Reads drain to EAGAIN with
  EINTR handling and incremental decoding. A 64 KiB per-connection read budget
  yields to other connections; an owner-only continuation set schedules the next
  pass without waiting for another network edge. Incomplete frames survive yields.
- Writes drain to EAGAIN/empty and preserve unsent bytes across partial writes.
  MSG_NOSIGNAL prevents a closed peer from terminating the process with SIGPIPE.
- Cross-thread output admission is limited to 256 KiB per connection per pending
  batch, 4 MiB and 4096 items per EventLoop pending queue. The IO thread consumes
  a bounded snapshot so producers cannot keep it in an endless drain loop.
  A snapshot and a newly filling queue can coexist: up to 8 MiB of payload per
  loop here, plus up to 256 KiB per connection's send buffer and container overhead.
  These are separate bounds, not a single global memory cap.
- sendToConnection returns false for unregistered connections or overflow.
  Overflow schedules an IO-owner close for the connection whose admission failed;
  it does not silently discard a frame and continue that connection. Under global
  saturation even a healthy connection can be rejected; these fixed limits are
  initial policy values, not performance-tuned capacity claims.
- close() now aborts pending output, enabling immediate owner cleanup after peer
  EOF, errors, timeout or overflow. This intentionally does not implement graceful
  half-close/request-response flushing. Complete frames read before EOF are
  delivered to the frame callback before the disconnect callback.
- Invalid frame lengths close immediately because there is no safe stream
  resynchronization point; the old repeated decode of the same invalid header is
  removed. Closing connections cannot be reactivated by updateActive().

Validation:

- Full Debug build succeeds; all 14 local CTest entries pass.
- Added 11 cases across Connection/EventLoop: maximum-sized frame and budget
  continuation, partial-write byte integrity, peer-close/SIGPIPE, reclaimable
  slow-peer overflow, ET continuation without another edge, frame-before-FIN
  callback ordering, per-connection overflow isolation, message-count/global-byte
  bounds, EPOLLOUT recovery when a slow peer resumes reading, and four concurrent
  producers preserving their individual message order.
- Updated close/invalid-length expectations and fixed socket ownership in the
  Connection test fixture (no double-close).
- Connection, EventLoop and ThreadLifecycle pass ASan and TSan. TSan uses the
  previously documented process-local setarch workaround. These are focused
  tests, not a guarantee of race freedom under arbitrary workloads.
- External-storage tests, complete PvE/PvP gameplay and load benchmarks remain
  unverified/unimplemented. Lobby, command and accepted-connection queues still
  need their own admission/backpressure policy; output limits do not solve those.

Reproduce focused networking checks (build each target first):

```bash
cmake --build build/asan --target test_connection test_event_loop test_thread_lifecycle -j 4
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 ctest --test-dir build/asan -R '^(Connection|EventLoop|ThreadLifecycle)$' --output-on-failure
cmake --build build/tsan --target test_connection test_event_loop test_thread_lifecycle -j 4
TSAN_OPTIONS=halt_on_error=1 setarch x86_64 -R ctest --test-dir build/tsan -R '^(Connection|EventLoop|ThreadLifecycle)$' --output-on-failure
```

## Stage 4: authoritative fixed-step simulation and room-local AOI

Completed (2026-12-04, local milestone commit):

- MOVE now updates persistent direction intent; each live moving player integrates
  exactly once per 50 ms simulation step. The latest accepted direction wins.
  A zero direction or STOP_MOVE stops movement. No new input is needed to keep
  moving. Clients must send zero direction on key release; this changes semantics
  from the old per-message displacement while keeping the existing wire schema.
- Phases are cooldown advancement, input acceptance, movement, then combat.
  Sequence dedup remains per player but its lifetime is now room-local. Invalid
  non-finite move/skill coordinates are rejected before consuming a sequence.
  Direction normalization uses double precision; positions clamp to +/-100000
  world units so long-running movement stays within safe AOI cell coordinates.
- Normal attacks have a 500 ms server cooldown and cannot target self. Skills
  require a live non-self target in range before consuming cooldown. The existing
  AoE skill still affects only its primary target; full AoE/PvE combat is later work.
- Command room identity is assigned by BattleManager from authenticated session
  routing. Workers group commands by room once; each room owns its TickEngine,
  dedup state, AOI grid and increasing Tick counter. Destroy/recreate resets these.
- Exactly one full visible-state message is generated per connected recipient
  per room Tick, containing the recipient and players in its nine-cell AOI.
  Clients must replace their visible set with each message; no AOI enter/leave
  delta protocol is implemented. Room snapshots contain the actual current Tick.
- Removed duplicate TickEngine state overrides with room_id/tick zero. Critical
  death broadcasts expand to actual players in the owning room, never player 0.
  Outbound callbacks run after releasing the room-state lock, permitting snapshot
  access without deadlock.
- Disconnect clears movement intent and suppresses subsequent commands/output for
  that player; the existing 30-second death grace period remains. Reconnect must
  explicitly restore this state in a later stage; it is not implemented here.

Validation:

- Full Debug build and 15 local CTest entries pass.
- Eight added TickEngine regression cases cover 1-vs-100 inputs per Tick over 20
  Ticks (both move 200 units), persistent intent, stop/latest intent, finite input
  and safe normalization, attack spam/cooldown, target/range validation, world
  boundaries, removed duplicate state, and invalid skill coordinates.
- Four WorkerSimulation cases cover two rooms sharing one worker with nearby and
  distant players, wrong-room input, one message per player per Tick, callback
  snapshot access, death recipients, room recreation and disconnect input gating.
- TickEngine, WorkerSimulation and ThreadLifecycle pass ASan and TSan, with the
  existing process-local setarch workaround for TSan.
- This is fixed simulation dt, not a real-time scheduling guarantee under overload.
  Worker scheduling does not catch up missed wall-clock Ticks. Command admission
  limits, reconnect epochs, complete modes/AI and durable settlement remain open.
  Database and end-to-end gameplay tests and performance claims remain unverified.

Reproduce focused checks:

```bash
cmake --build build/asan --target test_tick_engine test_logic_worker test_thread_lifecycle -j 4
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 ctest --test-dir build/asan -R '^(TickEngine|WorkerSimulation|ThreadLifecycle)$' --output-on-failure
cmake --build build/tsan --target test_tick_engine test_logic_worker test_thread_lifecycle -j 4
TSAN_OPTIONS=halt_on_error=1 setarch x86_64 -R ctest --test-dir build/tsan -R '^(TickEngine|WorkerSimulation|ThreadLifecycle)$' --output-on-failure
```

## Stage 5: reconnect barrier and connection generations

Completed (2026-12-04, local milestone commit):

- Sessions keep gameplay resume state separately from transport loss. Disconnect
  removes the old connection mapping immediately; duplicate old disconnects cannot
  extend the reconnect deadline. The deadline uses disconnected_at, not heartbeat
  activity, and rejects at exactly 30 seconds.
- Rebinding increments a server-owned connection_epoch and enters RECONNECTING.
  Only a matching session/epoch completion may restore IN_BATTLE. Occupied new
  connections, parallel reconnect attempts and stale completion callbacks are
  rejected. Gameplay transitions while offline update resume_state without
  resurrecting the transport.
- Worker reconnect operations check room/player membership and the grace period,
  clear the disconnected marker, stop old movement and reset sequence dedup for
  the new generation. Commands and disconnect operations carry epochs; old queued
  input and delayed close events cannot control the new connection.
- The worker generates a snapshot at its operation boundary before subsequent
  Tick output. Its callback posts to the lobby, which sends 5002 acknowledgement,
  then 5003 snapshot, then accepts new-epoch 4004 state messages. Worker deliveries
  carry room and epoch and are validated against the current lobby Session.
  This is server enqueue ordering; network overflow/disconnect can still prevent
  delivery. Clients must wait for successful acknowledgement and snapshot before
  sending battle input; sequence numbers may restart after reconnect.
- ReconnectRequest must contain session_id and matching player_id. The supplied
  room_id is advisory only; session state determines the authoritative room, even
  if the battle ended while offline. LoginResponse now includes player_id.
- Missing/expired battle restoration returns 40001 and restores the session to
  the lobby. Existing waiting-room membership may be resumed; interrupted matching
  returns to the lobby. Matcher now skips stale/non-matching queue entries so it
  cannot overwrite a reconnecting session. Complete queue dedup/refill is deferred.
- Password login cannot replace an active or grace-period battle identity. After
  expiry, a fresh password login is permitted. Ready rooms require online members.
  Existing settlement messages use the lobby's direct session send path so the
  new worker-delivery gate does not discard them after transitioning to the lobby.

Validation:

- Full Debug build succeeds and all 16 local CTest entries pass.
- Added 11 storage-free Reconnect cases: snapshot barrier state, generation gates,
  delayed old close/completion, exact deadline and heartbeat independence, occupied
  connections/parallel attempts, missing battle fallback, duplicate login, missing
  worker room, stale input/sequence restart, offline battle end, fresh login after
  expiry, and lobby/worker acknowledgement-snapshot-Tick ordering.
- Account lookup and clock injection make session tests deterministic; production
  still uses the existing MySQL/Redis path. Updated the external-storage test's
  expected intermediate RECONNECTING state, but did not run that database suite.
- Reconnect, WorkerSimulation and ThreadLifecycle pass ASan and TSan (the existing
  process-local setarch workaround is still needed for TSan).

Boundaries:

- Tests exercise session/worker/lobby components, not a database-backed socket
  reconnect end to end. MySQL/Redis provisioning and that demo remain pending.
- Resume state and epochs are authoritative in process memory; no process-crash
  recovery, cross-server migration or durable missed-event replay is implemented.
- The existing session_id remains the bearer credential. This stage does not add
  TLS, secure token rotation or password hashing. Snapshots are currently full-room
  snapshots, whereas normal Tick messages contain only the recipient's AOI.
- Match settlement still has placeholder statistics/storage writes. Real result
  capture and idempotent persistence are the next stage, before mode completion.

Reproduce focused checks:

```bash
cmake --build build/asan --target test_reconnect test_logic_worker test_thread_lifecycle -j 4
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 ctest --test-dir build/asan -R '^(Reconnect|WorkerSimulation|ThreadLifecycle)$' --output-on-failure
cmake --build build/tsan --target test_reconnect test_logic_worker test_thread_lifecycle -j 4
TSAN_OPTIONS=halt_on_error=1 setarch x86_64 -R ctest --test-dir build/tsan -R '^(Reconnect|WorkerSimulation|ThreadLifecycle)$' --output-on-failure
```

## Stage 6: real frozen results and transactional idempotent settlement

Completed (2026-12-04, local milestone commit):

- Each battle receives a fresh 128-bit getrandom match_id; room IDs are not database
  idempotency keys because they restart with the process. The worker freezes an
  immutable result on a room-operation boundary (manual end), or after the configured
  simulation Tick limit (default 1200 Ticks / 60 simulated seconds). Duplicate finish
  operations do not recapture data. Frozen rooms no longer simulate or reconnect.
- Results contain actual kills/deaths, HP damage dealt/taken, ranking and elapsed
  simulation Ticks. Overkill counts only HP actually removed. Disconnect grace
  expiry counts one unattributed death. Ranking compares kills, damage, then fewer
  deaths; equal scores share rank and player ID stabilizes ordering. Ranking is not
  a PvP/PvE victory rule, so this stage does not increment wins.
- Worker completion posts to the lobby. Rooms/sessions enter SETTLING/SETTLEMENT;
  the manager retains the exact result and match ID through write failures. Retries
  use exponential backoff starting at 200 ms and capped at 6.4 s, checked by the
  lobby timer. Payload conflicts stop automatic retries and retain the pending
  result with an error log. Success (including an identical replay) sends real
  6001/6002 data, returns sessions to the lobby and removes the worker/room state.
- Reconnect during pending settlement keeps the authoritative room and SETTLEMENT
  state; a snapshot completion racing with battle end cannot restore IN_BATTLE.
  Active settlement identities cannot be replaced by duplicate password login.
- New InnoDB battle_matches (match_id primary key) and battle_results (match_id,
  player_id composite primary key) tables store full results. On one borrowed
  connection, one transaction inserts the match, inserts every player result and
  increments total_games. Any failure rolls back all changes. An identical duplicate
  returns AlreadyStored; same ID with different canonical data returns Conflict.
  Canonical payload order is independent of player-vector order.
- MySQL automatic reconnect is disabled inside the transaction, preventing silent
  transaction loss during an intermediate statement. A failed/unknown COMMIT can
  be retried with the same ID and payload. Schema initialization now reports errors
  and verifies the transactional engine rather than silently ignoring DDL failures.
- The old battle_records/saveBattleResult helper remains for legacy tests; production
  settlement now uses the new atomic saveMatchResult API. Wins/rating remain unchanged.

Validation:

- Full Debug build succeeds; 17 local CTest entries pass.
- Eight new local Settlement cases cover actual lethal damage and duration, one-shot
  freezing, tied ranks, immutable retry after failure/ambiguous acknowledgement,
  invalid input, conflicting storage results, reconnect during settlement and ending
  while a reconnect is pending.
- Four real MySQL 8.0.46 tests pass: replay after client-pool recreation and payload
  conflict; second-player foreign-key failure rolls back the first player's record,
  counter and match marker; eight concurrent writers produce exactly one stored
  result and seven replays; distinct match IDs using the same room count separately.
- Settlement, Reconnect and WorkerSimulation pass ASan and TSan; TSan uses the
  existing process-local setarch workaround. SQL transaction tests ran in Debug.
- Installed mysql-server-core-8.0 in WSL. tests/run_mysql_settlement.py initializes
  its own temporary data directory, binds only 127.0.0.1:13306, creates/drops uniquely
  named test databases and stops/removes the temporary instance afterward. No
  persistent MySQL service or application-port database was provisioned. The script
  uses an insecure root account only for that disposable loopback test instance.

Reproduce:

```bash
cmake --build build/dev -j 4
ctest --test-dir build/dev -L local --output-on-failure
# Requires mysql-server-core-8.0; run as the regular WSL user, not root.
python3 tests/run_mysql_settlement.py
cmake --build build/asan --target test_settlement test_reconnect test_logic_worker -j 4
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 ctest --test-dir build/asan -R '^(Settlement|Reconnect|WorkerSimulation)$' --output-on-failure
cmake --build build/tsan --target test_settlement test_reconnect test_logic_worker -j 4
TSAN_OPTIONS=halt_on_error=1 setarch x86_64 -R ctest --test-dir build/tsan -R '^(Settlement|Reconnect|WorkerSimulation)$' --output-on-failure
```

Boundaries:

- Pending results/retry schedules remain in RAM; a crash before commit can lose
  them. This is transactional idempotency, not a durable outbox or exactly-once
  delivery guarantee. Client notifications are not durably replayed after reconnect.
- MySQL writes still run synchronously on the lobby and can stall other business
  work; moving persistence to a bounded executor is subsequent work. Shutdown does
  not guarantee pending matches settle or their final network responses are delivered.
- Automatic completion currently uses a prototype time limit, not team PvP victory
  or PvE boss/wave rules. Duration is simulated time, not wall-clock scheduling time.
- The new SQL tests use a real isolated database, but full TCP login/matching/battle/
  reconnect/settlement with Redis and the browser demo remains unverified.

## Stage 7: GameMode and 2v2 team PvP

Completed (2026-12-07, local milestone commit):

- Introduced a room-owned GameMode interface for initialization, pre/post Tick
  rules, scoreboard and result decoration. TeamPvpMode implements the first mode;
  movement/damage, AOI, networking, reconnect and transactional settlement remain
  shared. The future PvE entity/AI model is not implemented yet.
- MatchStartRequest.mode=1 selects 2v2 PvP and always requires four distinct eligible
  players. Mode 0 preserves the legacy sandbox and its configured room size, so
  existing Go bots are not silently switched to a different ruleset. Other modes
  are rejected. The lobby polls both supported queues.
- Players are sorted by ID and assigned alternately to teams 1/2, two per team,
  with symmetric fixed spawn positions. This is deterministic assignment, not
  rating-based balancing or party matchmaking. Attacks and all existing skills
  reject friendly targets before applying damage or consuming cooldown.
- Death starts a 60-Tick (3 simulated seconds) respawn countdown. Respawn restores
  HP and spawn position, clears movement/cooldowns and preserves accumulated combat
  statistics. Disconnected dead players do not count down or respawn until restored.
- Team score is the sum of credited kills. At a Tick boundary, a team reaching 10
  kills or the configured time limit ends the match; higher score wins and equal
  scores draw, including simultaneous equal scores at the threshold. Default time
  limit remains 1200 Ticks (60 simulated seconds). Administrative early finish is
  explicitly an abort with no winning team. No disconnect-forfeit rule is included.
- Winner-team members receive won=true/rank=1, losing members rank=2; draws/aborts
  credit no wins and share rank 1. Mode, teams, scores, finish reason and match ID
  are carried into settlement. Existing protobuf tags stay unchanged; new fields
  are appended for teams, respawn timers, scoreboard and remaining Ticks in state/
  snapshot messages, plus mode/outcome metadata in start/end/settlement messages.
- MySQL stores mode/team metadata in two additive InnoDB tables, without rewriting
  the previous tables. Player wins increment with total_games inside the same
  idempotent transaction. Original sandbox canonical payload encoding is preserved
  so pre-mode results can still be recognized on replay; PvP uses a v2 suffix.
- Matchmaking now holds incomplete eligible batches, filters duplicates/cancelled/
  disconnected entries and creates rooms only when a full valid roster exists.
  Queue polling uses a 256-entry snapshot budget and nonblocking Redis RPOP;
  failed enqueue does not transition the session into MATCHING. tryMatch returns
  the first created room ID rather than an accidental count of formed rooms.

Validation:

- Full Debug build succeeds and all 18 local CTest entries pass.
- Eleven TeamPvp cases cover team/spawn assignment, four-player enforcement,
  friendly attack/skill rejection, enemy kills and exact respawn boundary,
  disconnected respawn suppression, score-limit victory, timeout/draw, manual abort,
  worker wire state/snapshot/results, and distinct-player/queue-mode eligibility.
- All six isolated MySQL cases pass, including two new cases for team victories,
  draw and replay win counts, valid-but-conflicting outcomes, and rollback of mode
  metadata/team rows/wins when a later player's insertion fails.
- TeamPvp, Settlement and Reconnect pass ASan and TSan (the existing process-local
  setarch workaround is still used for TSan). SQL tests ran in Debug against the
  disposable MySQL instance; the temporary server was stopped afterward.

Reproduce:

```bash
cmake --build build/dev -j 4
ctest --test-dir build/dev -L local --output-on-failure
python3 tests/run_mysql_settlement.py
cmake --build build/asan --target test_team_pvp test_settlement test_reconnect -j 4
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 ctest --test-dir build/asan -R '^(TeamPvp|Settlement|Reconnect)$' --output-on-failure
cmake --build build/tsan --target test_team_pvp test_settlement test_reconnect -j 4
TSAN_OPTIONS=halt_on_error=1 setarch x86_64 -R ctest --test-dir build/tsan -R '^(TeamPvp|Settlement|Reconnect)$' --output-on-failure
```

Boundaries:

- This completes the server-side first PvP ruleset, not a browser-playable demo.
  Full TCP/Redis login-match-battle end-to-end validation is still pending; matching
  regression tests use the injectable queue backend. Real Redis RPOP changes are
  compiled but have not been exercised against a dedicated Redis service here.
- Respawn has no temporary invulnerability. Maps have no obstacles/collision;
  skills retain the prior primary-target-only implementation (no true AoE/dash).
- Queue batches live in process memory and have no crash recovery; cancellation
  followed by immediate rejoin does not guarantee a fresh FIFO position if an older
  Redis entry survives. This stage prevents duplicate/underfilled rooms, not every
  matchmaking fairness or distributed-queue problem.
- Synchronous persistence, in-memory pending results and non-durable notification
  delivery retain the limitations documented in Stage 6. No new throughput claims.

## Stage 8: cooperative PvE (2026-12-08)

Implemented:

1. `BattleEntity` distinguishes human players, monsters and bosses; `BattlePlayer`
   remains an alias for existing callers. The high bit of a uint64 ID is reserved
   for room-local NPCs. Network input, recipient fanout, reconnect and settlement
   accept human entities only; initial rosters reject invalid/reserved identities.
2. Match mode 2 forms parties of 2-4 eligible players. Each matching pass takes up
   to four, starts with at least two and leaves a single remainder waiting. There
   is no party invitation or grace window to wait for a full four-player team yet.
3. `CoopPveMode` creates three waves: N monsters, N+1 monsters, then one boss.
   Server AI selects the nearest living human (ID breaks distance ties), chases,
   stops and attacks through the same TickEngine commands and cooldowns as players.
   Bosses use existing skill 1 at close range, then basic attacks during cooldown.
4. Players share team 1, enemies team 2; friendly fire is rejected. PvE has no
   respawn. Clearing the boss credits every party member, including dead members.
   A whole-party wipe loses; otherwise final clear wins even at the deadline;
   otherwise reaching the configured Tick limit loses. Manual finish is an abort.
   Finish reasons are 2 timeout, 3 abort, 4 dungeon clear, 5 party wipe.
5. Snapshots/state include entity ID/kind, wave, total waves, alive enemy count and
   boss status. Existing protobuf field numbers remain intact. The legacy repeated
   `players` field now contains combat entities; NPC `player_id` is zero and clients
   must key entities by `entity_id`. Death notifications carry equivalent entity
   identities. JavaScript clients must preserve uint64 IDs using strings/BigInt.
6. PvE reuses connection epochs and reconnect snapshots, immutable result capture,
   and transactional idempotent persistence. Only human accounts produce ledger
   rows; victory increments all human teammates' wins once. Mode metadata uses
   existing additive tables without a schema migration. Old canonical result
   encodings remain unchanged; mode 2 uses the existing versioned suffix.

Verification:

- 19/19 local CTest entries passed. New CoopPve suite has 8 cases, including
  shared-Tick full combat through three waves, deadline/wipe precedence, server AI,
  boss skill/death identity, forged NPC command rejection and reconnect snapshots.
- TeamPvp suite now has 12 cases, including PvE party sizes 2, 3 and 4.
- 7/7 isolated real MySQL cases passed, including PvE win replay, dead teammate
  victory credit, timeout loss and human-only ledger rows.
- CoopPve, TeamPvp, Settlement and Reconnect passed ASan and TSan.

Reproduce from the WSL checkout:

```bash
cmake --build build/dev -j 4
ctest --test-dir build/dev -L local --output-on-failure
python3 tests/run_mysql_settlement.py
cmake --build build/asan --target test_coop_pve test_team_pvp test_settlement test_reconnect -j 4
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 ctest --test-dir build/asan -R '^(CoopPve|TeamPvp|Settlement|Reconnect)$' --output-on-failure
cmake --build build/tsan --target test_coop_pve test_team_pvp test_settlement test_reconnect -j 4
TSAN_OPTIONS=halt_on_error=1 setarch x86_64 -R ctest --test-dir build/tsan -R '^(CoopPve|TeamPvp|Settlement|Reconnect)$' --output-on-failure
```

Boundaries:

- This is a server-side ruleset with automated simulations, not a playable browser
  demo or full TCP/Redis gameplay validation. Browser/gateway and stress acceptance
  remain required next work; no new capacity claims are made.
- AI uses direct-line chasing without obstacles, navigation or telegraphed attacks.
  Skill 1 still affects its primary target only. Combat numbers are initial tuning,
  not balance measurements. The default match limit remains 1200 ticks (60 seconds
  of simulated time). Disconnected living players remain vulnerable; the existing
  30-second disconnect grace eventually kills them if still alive.
- Dead NPCs remain until room cleanup; this is bounded to at most 10 NPC entities
  per four-player room. New waves enter AOI before that Tick's state serialization.
- Persistence is still synchronous and pending retries are memory-only; this stage
  does not add crash recovery or durable result notification delivery.

## Stage 9: browser Canvas client and WebSocket gateway (2026-12-09)

Implemented:

1. Native browser Canvas client: login/auto-registration, PvE/PvP matchmaking,
   automatic ready, keyboard movement, click/nearest-target attack and skills,
   authoritative entities/HP/scores/waves/timer, settlement and rematching UI.
2. Node gateway maps one WebSocket to one TCP connection and translates JSON to
   existing framed Protobuf. IDs remain decimal strings throughout JSON conversion,
   including NPC IDs above 2^63. Runtime dependencies and lockfile are committed;
   browser assets are local and require no CDN or frontend bundling step.
3. Gateway validates Origin, request IDs, uint64 ranges, payload/frame lengths and
   finite coordinates. It has connection, input-rate, queued-byte and connect-timeout
   limits and closes both sides on failures; TCP parsing handles partial/coalesced
   frames. Static routes are allowlisted and include a same-origin CSP.
4. ReconnectResponse appends authoritative state and room ID without changing old
   tags. Browser restores the same tab's session, waits for the battle snapshot, or
   returns to the lobby when the old battle has settled. Movement stops on blur.
   Real integration found the existing network heartbeat deadline is about 5 seconds;
   browser heartbeat is therefore sent every 2 seconds, not on the deadline.
5. Server executable accepts environment configuration for ports, DB credentials and
   battle Tick limit. A reproducible runner provisions disposable MySQL/Redis and
   can either run acceptance tests or serve an interactive temporary demo.

Verification:

- 19/19 local CTest entries passed after C++/Protobuf changes.
- 6/6 Node gateway tests passed: exact uint64 transport, TCP fragmentation/coalescing,
  invalid frame rejection, live WS/TCP translation and teardown, static routing,
  Origin rejection, malformed/oversized requests, and connection admission limit.
- Real browser + gateway + C++ + Redis + MySQL passed PvE login, matching, keyboard
  movement/skill targeting, damage observation, reconnect snapshot and settlement.
  Four actual WebSocket clients then completed PvP match/start/timeout settlement.
  Post-settlement reconnect returned authoritative lobby state with room ID zero.
- Direct SQL checks passed: two matches, six human battle rows, sum(total_games)=6.
  These checks exercise real Redis matching, replacing Stage 7/8's pending E2E check.
- Desktop (1440px) and narrow (390px) browser screenshots inspected; no horizontal
  overflow or browser JS errors. Narrow layout is readable, but combat requires a
  keyboard; no touch controls are implemented.
- The temporary demo startup and Ctrl+C cleanup were verified; all four test ports
  were released.
- npm dependency audit reported zero vulnerabilities at installation. This is not
  a comprehensive security review. No throughput or saturation capacity is claimed.

See [web/README.md](web/README.md) for commands, environment, protocol and limits.
The actual browser test used installed Windows Chrome 158 / Node 24 through WSL;
WSL gateway used Node 22.23.5. Downloaded Linux Chromium was not required.

Boundaries: no client prediction/interpolation, no public TLS deployment, no account
security migration, no durable settlement replay to a disconnected client. Pending
server settlement retries remain memory-only and persistence remains synchronous.
Gateway limits do not bound every lobby/logic/storage queue. Mandatory stress/soak
and failure-recovery acceptance remains the next stage.

## Stage 10a: reproducible direct-TCP load baseline (2026-12-10)

Implemented:

1. Replaced the legacy Go bot loop: actual dial success accounting, continuous
   state reading, bounded lifetime and joined read goroutines, idle connection
   holding, real target selection and repeated PvP/PvE/mixed/reconnect scenarios.
   Generated Go Protobuf bindings replace the handwritten partial field parser.
2. Added fixed-size latency histograms, explicit offered/missed/written/observed
   command counters and timeout/censor accounting. Histograms use nearest rank on
   ordered buckets instead of indexing an unsorted sample vector. Empty samples
   have no percentile; errors and unresolved work remain visible.
3. Added per-entity input watermarks and opt-in worker raw CSV: actual Tick start
   intervals, computation time, schedule lateness, room/entity counts, drained and
   queued inputs, outgoing message and payload volume. A watermark confirms input
   consideration, not successful combat damage.
4. Added isolated Release benchmark orchestration, process CPU/RSS/fd sampling for
   generator/server/MySQL/Redis, transaction row/win checks, source/binary identity,
   original evidence retention and a deterministic report reducer. Predeclared
   budgets are configuration, never adjusted retrospectively to pass a run.
5. The initial repeated mixed workload exposed premature connection expiry. The
   EventLoop advanced its 10ms wheel once per epoll iteration, so more I/O advanced
   time faster. It now advances from elapsed steady-clock time before processing
   new timers/refreshes. Timer callbacks now run after detaching expired entries,
   avoiding iterator invalidation and deletion of a callback's newly rearmed ID.

Validation and regression evidence:

- A quiet connection with a 1000ms heartbeat deadline was removed after about
  239ms of busy wakeups in the old code; the new regression failed before the fix
  and passed afterward. The callback rearm/cancel regression also failed before
  the fix and passed afterward. A wall-clock expiry regression confirms timeouts
  still actually fire.
- 19/19 local CTest entries pass, including the new network timer and input
  watermark tests. EventLoop/TimerWheel/TickEngine/WorkerSimulation pass ASan/TSan.
- Five Go tests pass under the race detector; four Python analysis unit tests pass.
- Before the timer correction, 12/15 baseline runs passed and all three mixed-64
  runs failed. After correction, all 15 baseline runs passed. Reconnect repetitions
  were resumed as a complete fresh three-run set after interruption, with identical
  server/generator binaries; the report records that provenance.
- Single mixed-load steps at 256/1024/4096 clients all exceeded the predeclared
  latency budget. The 4096-client step also failed drain/coverage/delivery checks;
  it is explicitly not evidence of 4096 effective concurrent combat players.
- Raw load results and their limits are documented in the Stage 10a report linked
  from [benchmarks/README.md](benchmarks/README.md). Failed measurements are retained.

This is the first measured stress-testing milestone, not final pressure acceptance.
Long steady/soak runs, failure injection, sustained overload/recovery, separate host
capacity verification and gateway saturation testing are still required. No cloud
capacity is inferred from WSL loopback measurements.

## Next stages, in order

1. Stage 2 ownership/lifecycle work is implemented and tested as described above.
   Validate the full server path with isolated databases during end-to-end setup.
2. ET read/write and network output limits are implemented in Stage 3. Follow up
   with lobby/command/accept admission policies before claiming end-to-end bounds.
3. Stage 4 implements fixed-step movement, finite inputs, room-local AOI and Tick
   IDs with isolation/input-rate regression tests. Add bounded command admission
   and measure scheduling behavior under load later.
4. Stage 5 implements connection generations and ordered reconnect snapshots.
   Stage 6 captures real results and persists them transactionally/idempotently,
   tested against isolated MySQL. Stage 9 validates full TCP/Redis gameplay; add
   bounded asynchronous persistence and a durable result outbox separately.
5. Stage 7 implements 2v2 PvP. Stage 8 generalizes combat entities and implements
   cooperative PvE waves/AI/boss with mode-specific results and human-only settlement.
6. Stage 9 implements the browser Canvas client and WS-to-TCP gateway and validates
   real PvE/PvP flows with isolated databases. Keep existing Go bots on direct TCP
   for server load tests; measure the gateway separately.
7. Stage 10a adds measured direct-TCP baselines and fixes timer bugs found under
   mixed load. Continue the mandatory load/stress/soak and fault-recovery acceptance above.
   Deliver bot scenarios, collection scripts, raw evidence, a capacity report and
   a controlled before/after optimization comparison.

The browser client and gateway are implemented. Initial direct-TCP measurements
and the timer correction are implemented; full capacity and durability acceptance
remain pending.
