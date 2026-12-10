#!/usr/bin/env python3
"""Render a bounded claim from before/after raw measurements, retaining failures."""
import argparse
import hashlib
import json
from pathlib import Path
import tarfile
from analyze import analyze

parser = argparse.ArgumentParser()
parser.add_argument("--before", required=True)
parser.add_argument("--after", required=True)
parser.add_argument("--sweep", required=True)
parser.add_argument("--output", required=True)
args = parser.parse_args()
output = Path(args.output).resolve()
output.mkdir(parents=True, exist_ok=False)

def load(path):
    path = Path(path)
    config = json.loads((path / "config.json").read_text())
    cases = [path / f"{case['name']}-r{rep+1}" / "case.json" for case in config["cases"] for rep in range(config["repetitions"]) if (path / f"{case['name']}-r{rep+1}" / "case.json").exists()]
    expected = len(config["cases"]) * config["repetitions"]
    if len(cases) != expected:
        raise ValueError(f"Incomplete run: {path}: {len(cases)}/{expected}; inspect retained logs")
    results = [analyze(p.parent) for p in cases]
    return path, json.loads((path / "manifest.json").read_text()), results

before, bm, bs = load(args.before)
after, am, ats = load(args.after)
sweep, sm, ss = load(args.sweep)
assert json.loads((before / "config.json").read_text()) == json.loads((after / "config.json").read_text()), "before/after workload differs"
assert bm["robot_sha256"] == am["robot_sha256"], "before/after generators differ"
archives = []
for label, directory, results in (("before", before, bs), ("after", after, ats), ("sweep", sweep, ss)):
    archive = output / f"{label}.tar.gz"
    with tarfile.open(archive, "w:gz") as target:
        for file in sorted(directory.rglob("*")):
            if file.is_file(): target.add(file, arcname=f"{label}/{file.relative_to(directory)}")
    archives.append(f"- [{archive.name}]({archive.name}) · SHA256 `{hashlib.sha256(archive.read_bytes()).hexdigest()}`")
    (output / f"{label}-summary.json").write_text(json.dumps(results, indent=2) + "\n")

def cell(value):
    return "—" if value is None else str(round(value, 3)) if isinstance(value, float) else str(value)

def table(results):
    lines = ["| 场景/重复 | 通过 | 命令水位 P99 ms | Tick 计算 P99 μs | Tick 间隔 P99 μs | 发送命令/s | 服务端峰值 CPU %单核 | 服务端峰值 RSS MiB | 错误 / drain超时 |", "|---|---|---|---|---|---|---|---|---|"]
    for r in results:
        c = r["counters"]
        lines.append("| " + " | ".join(map(cell, [r["name"], "是" if r["passed"] else "否", r["command_latency"].get("p99_ms_upper"), r["compute_us"]["p99"], r["interval_us"]["p99"], c.get("commands_written", 0) / r["robot_elapsed_seconds"], r["resources"]["server"]["cpu_percent_one_core"]["max"], r["resources"]["server"]["peak_rss_mib"], f"{c.get('errors',0)} / {c.get('drain_timeouts',0)}"])) + " |")
    return "\n".join(lines)

def coverage(results):
    lines = ["| 场景 | 登录成功 | 战斗入场次数 | 写出命令 | 水位确认命令 | 收到结算 | DB 已结算的不同玩家 |", "|---|---|---|---|---|---|---|"]
    for result in results:
        c = result["counters"]
        values = [result["name"], c.get("login_ok",0), c.get("battle_starts",0), c.get("commands_written",0), c.get("commands_observed",0), c.get("settlements_received",0), result["sql"].get("players_settled")]
        lines.append("| " + " | ".join(map(cell,values)) + " |")
    return "\n".join(lines)

cpu = next(line.split(":", 1)[1].strip() for line in am["cpuinfo"].splitlines() if line.startswith("model name"))
failures = [f"- `{r['name']}`：{', '.join(r['failures'])}" for r in ss if not r["passed"]]
text = f"""# Stage 10a：WSL 短时负载基线与时间轮修复（2026-12-10）

## 结论与范围

本阶段得到可复现的短时实测，并通过混合负载发现、回归验证和修复了网络时间轮缺陷。
修复后的基线通过 **{sum(r['passed'] for r in ats)}/{len(ats)}** 轮，探索性阶梯通过 **{sum(r['passed'] for r in ss)}/{len(ss)}** 轮。
这不是最终容量认证：尚未执行 30 分钟稳定负载、2 小时 soak、数据库故障、慢读端、
持续过载后的恢复以及腾讯云独立部署测试。不得把最大短时通过人数写成“稳定支持 XX CCU”。

## 环境和预设预算

- CPU：{cpu}，WSL 可见 {am['cpu_count']} 个逻辑核；内存见原始 manifest。
- 系统：`{am['platform']}`；网络为 WSL 回环，服务器、机器人、MySQL、Redis共用此主机。
- Go：`{am['go']}`；MySQL/Redis/编译器版本、CMake Release 参数均记录在归档中。
- 每个活人机器人每秒 20 个命令槽；PvE 会实际打怪、推进波次并结算，PvP 会攻击与复活。
- 基线每场景重复三次，负载 15/20 秒（含爬坡），warmup 3 秒；探索性阶梯每档一次，负载 30 秒，warmup 10 秒。
- 对局上限 160 Tick（8 秒模拟时间），频繁创建/结算产生的负载与默认 60 秒演示不同。
- 预算在测试前设定：命令水位 P99 <=150ms、Tick 计算 P99 <=25ms、Tick 间隔 P99 <=60ms、错误为零。
- 所有计数含爬坡和 drain。延迟除 connect/login 外剔除 warmup，包含等待当前战斗结束的 drain。
  表中命令/s 是成功写出数除整个机器人生命周期，不能当成纯稳定窗口吞吐。

## 发现的问题与修复依据

旧 EventLoop 每执行一轮 epoll 就推进一个 10ms 时间轮槽，网络繁忙时使超时钟加速。
独立回归测试配置 1000ms 心跳，约 239ms 的密集唤醒后安静连接已被移除，测试在修复前失败。
另一个回归表明：到期回调重新注册自己的 ID 后，新定时器无法取消；到期回调期间直接删除
当前遍历元素还存在迭代器失效风险。

修复将时间轮推进绑定到 steady_clock 真实经过时间，并先摘除到期批次和索引，再执行回调。
两个原先失败的回归均通过，真实到期测试仍能触发断线；19 项本地 CTest 以及相关 ASan/TSan 通过。
前后负载配置、Go 机器人二进制完全相同。修复后测试曾中断，最终使用原来的 12 轮非重连结果，
以及 2026-12-10 重新执行的完整三轮重连结果；服务器与机器人二进制摘要一致。
补测的独立 MySQL 端口从无法绑定的 13308 改为 13318，详见归档 RECOVERY.md 和 recovery-manifest.json。这里的对照证明修复效果，不把正确性修复包装成一般吞吐优化。

### 修复前混合场景（失败证据保留）

{table([r for r in bs if r['name'].startswith('mixed-')])}

失败中的 ledger_mismatch 表示“客户端收到结算数”和数据库战绩行数不一致，
**不能据此断言数据库重复入账**。原始 SQL 还分别保留行数、total_games、wins 和 NPC 行数。

### 修复后基线

{table(ats)}

### 修复后探索性阶梯

{table(ss)}

{coverage(ss)}

入场次数包含同一玩家的再次匹配，不能当成去重战斗玩家数。4096 人档的有效命令确认样本很少，
大量工作被超时/退出中断，因此它的较低 Tick 计算耗时不意味着更高效；实际有效战斗负载未达到计划值。
不能单独引用这一档的成功延迟分位数而省略失败与中断工作。

单次阶梯用于寻找下一轮验证区间；如果任一预算失败，该档不能被算作通过。
此外还应查看生成器 CPU、错过的命令槽与实际写出量，排除同机压测端限制。

{chr(10).join(failures) if failures else '本次阶梯未触发预设失败条件；未找到饱和点不代表无限扩展。'}

## 正确性、采样和尚未覆盖的范围

- 每轮核对连接回收、跨房间/倒退 Tick、已写命令的去向守恒，以及客户端结算数、DB 战绩行数、total_games、wins。
- 命令水位是输入高水位，**不等于每条攻击成功造成伤害**。死亡、重连、结算和退出中断的计时单独列出，超时不进入成功延迟分位数。
- Go 延迟是 1ms 桶上界；Tick 原始精度为 μs，CPU 100% 表示一个逻辑核。
  CPU 仅使用间隔至少 250ms 的相邻采样，避免启动时极短间隔把 /proc jiffy 量化误差放大成虚假峰值。每 worker 每 Tick CSV 会产生少量采集开销。
- 每轮机器人退出后观察 2 秒，检查 worker 房间/输入队列归零。这个短观察不证明长期无泄漏。
- 采集了服务器、生成器、MySQL、Redis 的 CPU/RSS/fd；尚无完整大厅/IO 队列与单次数据库提交延迟。
- 未测试 WebSocket 网关容量、云主机、异机网络，也没有进行最终持续负载或故障恢复验收。

## 版本定位与复现

测量发生在阶段提交前，parent HEAD 为 `{am['git_head']}`；不能将该 HEAD 单独当成实测版本。
归档保存了源码快照、脏状态和二进制摘要，可以分别重建修复前后版本。

- 修复前服务器 SHA256：`{bm['server_sha256']}`
- 修复后服务器 SHA256：`{am['server_sha256']}`
- 前后共同机器人 SHA256：`{am['robot_sha256']}`

{chr(10).join(archives)}

归档内每轮包含 case.json、robot.json、resources.csv、worker CSV、日志和 summary.json。
命令、参数及重建方法见 [压测说明](../../../benchmarks/README.md)。
使用 `python3 benchmarks/analyze.py <解压后的场景目录>` 可重新核对单轮结果。
"""
(output / "REPORT.md").write_text(text)
print(output / "REPORT.md")
