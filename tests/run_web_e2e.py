#!/usr/bin/env python3
"""Run browser -> WS gateway -> real C++/Redis/MySQL against disposable stores.
Requires npm ci and npx playwright install chromium in web/.
"""
import argparse
import os
from pathlib import Path
import shutil
import socket
import subprocess
import tempfile
import time

parser = argparse.ArgumentParser()
parser.add_argument("--demo", action="store_true", help="keep the isolated demo running until Ctrl+C; data is temporary")
args = parser.parse_args()
repo = Path(__file__).resolve().parents[1]

def wait_port(port, process):
    deadline = time.monotonic() + 30
    while time.monotonic() < deadline:
        if process.poll() is not None:
            raise RuntimeError(f"Process exited before port {port} was ready")
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=.2):
                return
        except OSError:
            time.sleep(.1)
    raise TimeoutError(f"Port {port} did not become ready")

# Refuse occupied ports rather than accidentally attaching to developer services.
for port in (13307, 16379, 19000, 18080):
    with socket.socket() as probe:
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        probe.bind(("127.0.0.1", port))
for name in ("mysqld", "mysql", "redis-server", "node"):
    if not shutil.which(name):
        raise SystemExit(f"Missing executable: {name}")
processes = []
with tempfile.TemporaryDirectory(prefix="miniarena-web-") as directory:
    root = Path(directory)
    log_path = root / "processes.log"
    with log_path.open("w+") as log:
        def start(args, env=None, cwd=repo):
            p = subprocess.Popen(args, env=env, cwd=cwd, stdout=log, stderr=log, start_new_session=True)
            processes.append(p)
            return p
        try:
            subprocess.run(["mysqld", "--no-defaults", "--initialize-insecure", f"--datadir={root / 'data'}"], stdout=log, stderr=log, check=True)
            mysql = start(["mysqld", "--no-defaults", f"--datadir={root / 'data'}", f"--socket={root / 'mysql.sock'}", f"--pid-file={root / 'mysql.pid'}", "--bind-address=127.0.0.1", "--port=13307", "--mysqlx=0", "--skip-log-bin", f"--secure-file-priv={root}"])
            wait_port(13307, mysql)
            sql = ["mysql", "--no-defaults", "--protocol=TCP", "-h127.0.0.1", "-P13307", "-uroot", "--batch", "--skip-column-names"]
            subprocess.run(sql + ["-e", "CREATE DATABASE miniarena_web_test"], check=True)
            redis = start(["redis-server", "--bind", "127.0.0.1", "--port", "16379", "--save", "", "--appendonly", "no", "--dir", str(root)])
            wait_port(16379, redis)
            env = dict(os.environ, MINIARENA_PORT="19000", MINIARENA_MYSQL_PORT="13307", MINIARENA_MYSQL_USER="root", MINIARENA_MYSQL_PASS="", MINIARENA_MYSQL_DB="miniarena_web_test", MINIARENA_REDIS_PORT="16379", MINIARENA_BATTLE_TICKS="1200" if args.demo else "200")
            server = start([str(repo / "build/dev/src/main/miniarena_server")], env)
            wait_port(19000, server)
            gateway = start(["node", "server.mjs"], dict(os.environ, WEB_PORT="18080", TCP_PORT="19000"), repo / "web")
            wait_port(18080, gateway)
            if args.demo:
                print("Demo ready: http://127.0.0.1:18080 -- use separate tabs and different accounts. Ctrl+C cleans temporary data.", flush=True)
                try:
                    while all(p.poll() is None for p in processes):
                        time.sleep(1)
                    raise RuntimeError("A demo process exited unexpectedly")
                except KeyboardInterrupt:
                    pass
            else:
                subprocess.run([os.environ.get("MINIARENA_E2E_NODE", "node"), "test/e2e.mjs"], cwd=repo / "web", timeout=90, check=True)
            output = subprocess.check_output(sql + ["-e", "SELECT COUNT(*) FROM miniarena_web_test.battle_matches; SELECT COUNT(*) FROM miniarena_web_test.battle_results; SELECT SUM(total_games) FROM miniarena_web_test.players;"], text=True)
            if not args.demo:
                assert output.split() == ["2", "6", "6"], output
                print("PASS database: 2 matches, 6 human ledger rows, total_games sum = 6")
        except BaseException:
            log.flush()
            print(log_path.read_text()[-12000:])
            raise
        finally:
            for p in reversed(processes):
                p.terminate()
                try:
                    p.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()
