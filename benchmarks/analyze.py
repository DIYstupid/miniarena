#!/usr/bin/env python3
"""Deterministic reduction of raw JSON/CSV evidence; no capacity extrapolation."""
import csv
import json
import math
from pathlib import Path

def percentile(values, q):
    if not values:
        return None
    ordered = sorted(values)
    return ordered[max(0, math.ceil(len(ordered) * q) - 1)]

def distribution(values):
    return {"n": len(values), "p50": percentile(values, .5), "p95": percentile(values, .95), "p99": percentile(values, .99), "max": max(values) if values else None}

def analyze(directory):
    directory = Path(directory)
    meta = json.loads((directory / "case.json").read_text())
    robot = json.loads((directory / "robot.json").read_text())
    counters = robot["counters"]
    ticks = []
    tail = []
    for path in directory.glob("worker-*.csv"):
        with path.open() as stream:
            rows = list(csv.DictReader(stream))
        if not rows:
            raise ValueError(f"empty metrics: {path}")
        tail.append(rows[-1])
        ticks.extend(row for row in rows if meta["bot_start_unix"] + meta["warmup_seconds"] <= int(row["unix_us"]) / 1e6 <= meta["bot_end_unix"])
    if len(tail) != 2:
        raise ValueError("Expected two worker metric files")
    with (directory / "resources.csv").open() as stream:
        resources = list(csv.DictReader(stream))
    roles = {}
    for role in {r["role"] for r in resources}:
        rows = [r for r in resources if r["role"] == role]
        cpu = []
        for previous, current in zip(rows, rows[1:]):
            elapsed = float(current["unix_s"]) - float(previous["unix_s"])
            # /proc CPU counters have jiffy granularity. The initial pre-launch
            # and first loop sample may be <1ms apart: do not turn one jiffy
            # crossing into a physically impossible CPU peak.
            if elapsed >= .25:
                cpu.append(100 * (float(current["cpu_s"]) - float(previous["cpu_s"])) / elapsed)
        roles[role] = {"cpu_percent_one_core": distribution(cpu), "peak_rss_mib": max(int(r["rss_bytes"]) for r in rows) / 1048576, "first_fds": int(rows[0]["fds"]), "last_fds": int(rows[-1]["fds"])}
    sql = meta["sql"]
    integrity = sql["rows"] == sql["total_games"] == counters.get("settlements_received", 0) and sql["wins"] == counters.get("wins_received", 0) and sql["npc_rows"] == 0
    command = robot["latencies"].get("command_to_watermark", {})
    compute = distribution([int(r["compute_us"]) for r in ticks])
    interval = distribution([int(r["interval_us"]) for r in ticks])
    limits = meta["budgets"]
    failures = []
    for name in ("errors", "invariant_failures", "drain_timeouts", "commands_expired", "not_launched"):
        if counters.get(name, 0): failures.append(name)
    accounted = counters.get("commands_observed", 0) + counters.get("commands_expired", 0) + sum(value for key, value in counters.items() if key.startswith("commands_censored_"))
    if accounted != counters.get("commands_written", 0): failures.append("command_accounting")
    slots_accounted = sum(counters.get(key, 0) for key in ("scheduler_slots_missed", "slots_without_live_player", "commands_attempted", "reconnect_attempts"))
    if slots_accounted != counters.get("battle_slots_offered", 0): failures.append("offered_slot_accounting")
    if meta.get("generator_exit", 0) != 0: failures.append("generator_exit")
    if counters.get("login_ok", 0) != meta["bots"]: failures.append("login_count")
    if counters.get("live_connections", 0): failures.append("bot_connection_leak")
    if not integrity: failures.append("ledger_mismatch")
    if any(int(r["rooms"]) or int(r["queued"]) for r in tail): failures.append("worker_not_reclaimed")
    if not ticks: failures.append("missing_tick_samples")
    elif compute["p99"] > limits["tick_compute_p99_us"] or interval["p99"] > limits["tick_interval_p99_us"]: failures.append("tick_budget")
    if meta["scenario"] != "idle":
        if "players_settled" in sql and sql["players_settled"] != meta["bots"]: failures.append("incomplete_player_coverage")
        if not isinstance(command.get("p99_ms_upper"), (int, float)) or command["p99_ms_upper"] > limits["command_p99_ms"]: failures.append("command_latency_budget")
        if not counters.get("settlements_received"): failures.append("no_completed_battles")
        if not counters.get("damage_dealt"): failures.append("no_combat_damage")
    if meta["scenario"] == "reconnect" and counters.get("reconnect_snapshots", 0) != meta["bots"]: failures.append("reconnect_count")
    result = {"name": meta["name"], "passed": not failures, "failures": failures, "compute_us": compute, "interval_us": interval, "lateness_us": distribution([int(r["lateness_us"]) for r in ticks]), "compute_over_50ms": sum(int(r["compute_us"]) > 50000 for r in ticks), "interval_over_55ms": sum(int(r["interval_us"]) > 55000 for r in ticks), "interval_over_100ms": sum(int(r["interval_us"]) > 100000 for r in ticks), "peak_worker_humans": max((int(r["humans"]) for r in ticks), default=0), "peak_worker_npcs": max((int(r["npcs"]) for r in ticks), default=0), "command_latency": command, "resources": roles, "counters": counters, "sql": sql, "robot_elapsed_seconds": robot["elapsed_seconds"]}
    (directory / "summary.json").write_text(json.dumps(result, indent=2) + "\n")
    return result

if __name__ == "__main__":
    import argparse
    parser = argparse.ArgumentParser()
    parser.add_argument("directory")
    args = parser.parse_args()
    print(json.dumps(analyze(args.directory), indent=2))
