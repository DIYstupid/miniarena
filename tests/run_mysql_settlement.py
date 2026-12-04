#!/usr/bin/env python3
"""Run settlement SQL tests against a disposable loopback-only MySQL instance."""
import argparse
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import time

parser = argparse.ArgumentParser()
parser.add_argument("--binary", default="build/dev/tests/test_settlement_mysql")
parser.add_argument("--port", type=int, default=13306)
args = parser.parse_args()
if args.port == 3306:
    parser.error("refusing the application database port")
mysqld = shutil.which("mysqld")
if not mysqld:
    parser.error("install mysql-server-core-8.0 first")
with tempfile.TemporaryDirectory(prefix="miniarena-mysql-") as directory:
    root = Path(directory)
    data = root / "data"
    log = root / "server.log"
    subprocess.run([mysqld, "--no-defaults", "--initialize-insecure", f"--datadir={data}",
                    f"--log-error={log}"], check=True)
    server = subprocess.Popen([mysqld, "--no-defaults", f"--datadir={data}",
        f"--socket={root / 'mysql.sock'}", f"--pid-file={root / 'mysql.pid'}",
        f"--log-error={log}", "--bind-address=127.0.0.1", f"--port={args.port}",
        "--mysqlx=0", "--skip-log-bin", f"--secure-file-priv={root}"])
    try:
        deadline = time.monotonic() + 30
        while time.monotonic() < deadline:
            if server.poll() is not None:
                raise RuntimeError(log.read_text())
            if log.exists() and "ready for connections" in log.read_text():
                break
            time.sleep(0.1)
        else:
            raise TimeoutError(log.read_text())
        environment = dict(os.environ, MINIARENA_TEST_MYSQL_PORT=str(args.port))
        result = subprocess.run([str(Path(args.binary).resolve())], env=environment, timeout=60)
        if result.returncode:
            raise SystemExit(result.returncode)
    finally:
        server.terminate()
        try:
            server.wait(timeout=20)
        except subprocess.TimeoutExpired:
            server.kill()
            server.wait()
