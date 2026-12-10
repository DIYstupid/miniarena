#!/usr/bin/env python3
"""Release direct-TCP benchmark against disposable stores. No application DB touched."""
import argparse
import csv
import hashlib
import json
import os
from pathlib import Path
import platform
import shutil
import socket
import subprocess
import tempfile
import tarfile
import time
from analyze import analyze

REPO = Path(__file__).resolve().parents[1]
parser = argparse.ArgumentParser()
parser.add_argument("--config", default=str(REPO / "benchmarks/baseline.json"))
parser.add_argument("--output", required=True, help="new directory, never overwrite previous evidence")
parser.add_argument("--mysql-port", type=int, default=13308)
args = parser.parse_args()
if not 1024 <= args.mysql_port <= 65535 or args.mysql_port in (3306, 16380, 19001):
    parser.error("use an isolated non-application MySQL port")
config = json.loads(Path(args.config).read_text())
out = Path(args.output).resolve()
out.mkdir(parents=True, exist_ok=False)
(out / "config.json").write_text(json.dumps(config, indent=2))
server_binary = REPO / "build/release/src/main/miniarena_server"
robot_binary = REPO / "build/robot"

def capture(command):
    return subprocess.check_output(command, cwd=REPO, text=True).strip()

def wait_port(port, process):
    until = time.monotonic() + 30
    while time.monotonic() < until:
        if process.poll() is not None: raise RuntimeError(f"process exited before port {port}")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=.2): return
        except OSError: time.sleep(.1)
    raise TimeoutError(f"port {port}")

def stop(process):
    if process.poll() is None:
        process.terminate()
        try: process.wait(timeout=15)
        except subprocess.TimeoutExpired: process.kill(); process.wait()

for executable in ("mysqld", "mysql", "redis-server", "redis-cli", "go"):
    if not shutil.which(executable): raise SystemExit(f"Missing {executable}")
for port in (args.mysql_port, 16380, 19001):
    with socket.socket() as sock:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1); sock.bind(("127.0.0.1", port))
cache = (REPO / "build/release/CMakeCache.txt").read_text()
if "CMAKE_BUILD_TYPE:STRING=Release" not in cache: raise SystemExit("Release build required")
manifest = {"runner_args": vars(args), "git_head": capture(["git", "rev-parse", "HEAD"]), "git_status": capture(["git", "status", "--short"]), "platform": platform.platform(), "cpu_count": os.cpu_count(), "cpuinfo": Path("/proc/cpuinfo").read_text().split("\n\n")[0], "meminfo": Path("/proc/meminfo").read_text(), "go": capture(["go", "version"]), "mysql": capture(["mysqld", "--version"]), "redis": capture(["redis-server", "--version"]), "compiler": capture(["c++", "--version"]), "server_sha256": hashlib.sha256(server_binary.read_bytes()).hexdigest(), "robot_sha256": hashlib.sha256(robot_binary.read_bytes()).hexdigest(), "topology": "WSL loopback; generator, game and both databases share the host", "created_unix": time.time()}
# Include newly added source files too; a dirty HEAD alone cannot identify a measurement.
with tarfile.open(out / "source.tar.gz", "w:gz") as archive:
    paths = set(capture(["git", "ls-files", "--cached", "--others", "--exclude-standard"]).splitlines())
    for relative in sorted(paths):
        if relative.startswith(("src/", "proto/", "robot/", "benchmarks/")) or relative == "CMakeLists.txt":
            archive.add(REPO / relative, arcname=relative)
manifest["source_archive_sha256"] = hashlib.sha256((out / "source.tar.gz").read_bytes()).hexdigest()
(out / "manifest.json").write_text(json.dumps(manifest, indent=2))
(out / "source.patch").write_text(capture(["git", "diff", "HEAD"]))
(out / "CMakeCache.txt").write_text(cache)
clock_ticks = os.sysconf("SC_CLK_TCK")

def sample(writer, role, process):
    if process.poll() is not None: return
    try:
        path = Path(f"/proc/{process.pid}")
        fields = (path / "stat").read_text().split(") ", 1)[1].split()
        pages = int((path / "statm").read_text().split()[1])
        fds = list((path / "fd").iterdir())
        sockets = 0
        for fd in fds:
            try: sockets += os.readlink(fd).startswith("socket:")
            except FileNotFoundError: pass
        writer.writerow([time.time(), role, process.pid, (int(fields[11]) + int(fields[12])) / clock_ticks, pages * os.sysconf("SC_PAGE_SIZE"), fields[17], len(fds), sockets])
    except (FileNotFoundError, ProcessLookupError): pass

processes = []
summaries = []
with tempfile.TemporaryDirectory(prefix="miniarena-bench-") as temporary:
    root = Path(temporary)
    with (out / "stores.log").open("w") as stores_log:
        def start(command, log, env=None):
            p = subprocess.Popen(command, cwd=REPO, env=env, stdout=log, stderr=log, start_new_session=True)
            processes.append(p); return p
        try:
            subprocess.run(["mysqld", "--no-defaults", "--initialize-insecure", f"--datadir={root / 'data'}"], check=True, stdout=stores_log, stderr=stores_log)
            mysql = start(["mysqld", "--no-defaults", f"--datadir={root / 'data'}", f"--socket={root / 'mysql.sock'}", f"--pid-file={root / 'mysql.pid'}", f"--port={args.mysql_port}", "--bind-address=127.0.0.1", "--mysqlx=0", "--skip-log-bin", f"--secure-file-priv={root}"], stores_log)
            wait_port(args.mysql_port, mysql)
            redis = start(["redis-server", "--bind", "127.0.0.1", "--port", "16380", "--save", "", "--appendonly", "no", "--dir", str(root)], stores_log)
            wait_port(16380, redis)
            sql = ["mysql", "--no-defaults", "--protocol=TCP", "-h127.0.0.1", f"-P{args.mysql_port}", "-uroot", "--batch", "--skip-column-names"]
            for case in config["cases"]:
                for repetition in range(config["repetitions"]):
                    name = f"{case['name']}-r{repetition+1}"
                    directory = out / name; directory.mkdir()
                    print(f"RUN {name}", flush=True)
                    # Only this runner's disposable DB/Redis are reset.
                    subprocess.run(sql + ["-e", "DROP DATABASE IF EXISTS miniarena_bench; CREATE DATABASE miniarena_bench"], check=True)
                    subprocess.run(["redis-cli", "-p", "16380", "FLUSHDB"], check=True, stdout=subprocess.DEVNULL)
                    with (directory / "server.log").open("w") as server_log, (directory / "generator.log").open("w") as robot_log, (directory / "resources.csv").open("w") as resource_log:
                        env = dict(os.environ, MINIARENA_PORT="19001", MINIARENA_MYSQL_PORT=str(args.mysql_port), MINIARENA_MYSQL_USER="root", MINIARENA_MYSQL_PASS="", MINIARENA_MYSQL_DB="miniarena_bench", MINIARENA_REDIS_PORT="16380", MINIARENA_BATTLE_TICKS=str(config["battle_ticks"]), MINIARENA_METRICS_DIR=str(directory))
                        server = start([str(server_binary)], server_log, env); wait_port(19001, server)
                        writer = csv.writer(resource_log); writer.writerow(["unix_s", "role", "pid", "cpu_s", "rss_bytes", "threads", "fds", "sockets"])
                        sample(writer, "server", server)
                        command = [str(robot_binary), "-addr", "127.0.0.1:19001", "-scenario", case["scenario"], "-bots", str(case["bots"]), "-rate", str(case["rate"]), "-commands", str(case["commands"]), "-duration", f"{case['duration_seconds']}s", "-warmup", f"{config['warmup_seconds']}s", "-drain", f"{config['drain_seconds']}s", "-prefix", name, "-output", str(directory / "robot.json")]
                        bot_start = time.time(); bot = start(command, robot_log)
                        deadline = time.monotonic() + case["duration_seconds"] + config["drain_seconds"] + 15
                        while bot.poll() is None:
                            for role, proc in (("server", server), ("generator", bot), ("mysql", mysql), ("redis", redis)): sample(writer, role, proc)
                            if server.poll() is not None: raise RuntimeError("game server crashed")
                            if time.monotonic() > deadline: raise TimeoutError("generator did not terminate")
                            time.sleep(.5)
                        bot_end = time.time()
                        time.sleep(2)
                        sample(writer, "server", server)
                        result = capture(sql + ["-e", "SELECT COUNT(*) FROM miniarena_bench.battle_matches; SELECT COUNT(*) FROM miniarena_bench.battle_results; SELECT COALESCE(SUM(total_games),0),COALESCE(SUM(wins),0) FROM miniarena_bench.players; SELECT COUNT(*) FROM miniarena_bench.battle_results WHERE player_id>=9223372036854775808; SELECT COUNT(*) FROM miniarena_bench.players WHERE total_games>0;"])
                        values = list(map(int, result.split()))
                        stop(server)
                        metadata = dict(case, name=name, repetition=repetition+1, warmup_seconds=config["warmup_seconds"], bot_start_unix=bot_start, bot_end_unix=bot_end, generator_exit=bot.returncode, command=command, budgets=config["budgets"], sql=dict(zip(("matches", "rows", "total_games", "wins", "npc_rows", "players_settled"), values)))
                        (directory / "case.json").write_text(json.dumps(metadata, indent=2))
                    summary = analyze(directory); summaries.append(summary)
                    (out / "summary.json").write_text(json.dumps(summaries, indent=2))
                    print(f"DONE {name}: {'PASS' if summary['passed'] else 'FAIL'} {summary['failures']}", flush=True)
        finally:
            for process in reversed(processes): stop(process)
if not all(s["passed"] for s in summaries): raise SystemExit(1)
