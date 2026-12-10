# Direct TCP 压测与基线采集

此阶段建立可信的负载和观测工具，并运行短时基线／探索性负载阶梯。
**这不等于完成最终压力验收**：30 分钟稳定负载、2 小时 soak、超过容量后的恢复、
慢读端／数据库故障、优化前后对照及腾讯云测量仍需后续执行。

## 构建与运行

在 WSL 项目根目录执行。需要 Go >= 1.23、已安装的 C++ 构建依赖、MySQL 和 Redis；
本机 Go 位于 `~/.local/go/bin`。

```bash
export PATH="$HOME/.local/go/bin:$PATH"
cmake -S . -B build/release -G Ninja -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTS=OFF
cmake --build build/release -j 4
(cd robot && go build -o ../build/robot .)
python3 benchmarks/run.py --config benchmarks/smoke.json --output benchmarks/results/my-smoke
python3 benchmarks/run.py --config benchmarks/baseline.json --output benchmarks/results/my-baseline
python3 benchmarks/run.py --config benchmarks/sweep.json --output benchmarks/results/my-sweep
```

输出目录必须是新目录，不能覆盖旧证据。运行器只操作自己创建的临时 MySQL/Redis，
默认独立端口为 13308/16380，游戏端口为 19001；发现端口占用就退出。
每个场景重新启动服务器、重建临时数据库并清空这个独立 Redis。
结束后清理进程和临时数据库，保留结果文件。
若 MySQL 测试端口被占用，可使用 `--mysql-port 13318`；仍拒绝应用默认端口 3306。

- `smoke.json`：8 人 PvE 与重连验证。
- `baseline.json`：空闲保持连接、32 人 PvP、32 人 PvE、64 人混合、32 人重连，各重复 3 次。
- `sweep.json`：256/1024/4096 人混合探索性阶梯，各 1 次。用于寻找下一轮测试范围，不能据此给出稳定容量。
- 所有战斗使用真实服务器逻辑。测试设置 160 Tick 对局，便于频繁覆盖创建、战斗、结算和再次匹配；
  其负载形态不同于默认 1200 Tick 演示和未来长对局。
- `duration_seconds` 包括连接爬坡；到期后停止再次匹配，当前战斗继续发送命令、等待结算，最长 `drain_seconds`。
  机器人全部退出后再观察 2 秒回收。这段 drain 仍然有战斗负载，不能称为纯空闲冷却期。

独立运行机器人可连接指定开发服务器（它会自动注册测试账号并写入战绩）：

```bash
build/robot -addr 127.0.0.1:9000 -scenario pve -bots 32 -rate 32   -commands 20 -duration 30s -warmup 5s -drain 65s -prefix manual_pve -output robot.json
```

默认演示对局最长 60 秒，手动测试时应相应增加 drain；基准运行器使用缩短后的 8 秒对局。
原来的 `-test conn/battle/throughput/stability` 已被显式场景参数替代。
PvP/重连人数必须是 4 的倍数，PvE 为偶数，混合为 8 的倍数。

## 负载行为

机器人持续接收状态，心跳每 1.5 秒发送。空闲场景登录后保持连接直到期限，
不会像旧版一样登录即退出。战斗按固定命令槽率执行，向当前可见的最近敌人靠近、
普攻或使用技能；同队不会被当成目标，NPC 的完整 uint64 ID 来自服务器快照。
没有可见敌人时向场地中心移动。死亡时不继续生成战斗命令。
每人按固定的编号/槽位规则选择动作，调度和网络顺序仍可能改变实际对局。

重连场景在负载开始约 5 秒后让每个进入战斗的客户端断线一次，等待 50ms 后重连，
重新获取服务端快照。连接代次内只有一个写协程；结束时关闭连接并等待读协程退出。
当前没有慢读、恶意流量或数据库故障注入场景。

## 测量口径

| 数据 | 口径 |
|---|---|
| connect/login | 真实拨号、登录响应延迟，包含爬坡；成功后才累计成功连接数 |
| command_to_watermark | 发起命令编码/写入到收到自己 `input_sequence >= sequence` 的状态；不是伤害成功确认 |
| reconnect_snapshot | 主动断线到收到 5003 快照，包含故意等待的 50ms |
| last_state_to_settlement | 客户端最后一份状态到收到 6002；不是单独的数据库提交耗时 |
| commands_observed | 经过状态水位确认的命令；死亡/重连/结算/退出中断计时的命令单独计数 |
| commands_expired | 发出超过 5 秒仍未观察到水位的命令，不进入成功延迟分位数 |
| scheduler_slots_missed | Go ticker 因调度错过的命令槽，不能当成已提供给服务器的负载 |
| compute_us | 一次 LogicWorker Tick 的实际耗时，包含状态组装及发送回调，不含 CSV 写入 |
| interval_us | 相邻 Tick 起点间隔；小计算耗时不代表始终按 50ms 调度 |
| lateness_us | 本次起点间隔超过 50ms 的部分；当前调度器不会追赶累积的模拟时间偏差 |
| rooms/humans/npcs | 每个 worker 当 Tick 开始时的运行房间、人类实体、存活 NPC；人类包含死亡/断线者 |
| commands/queued | 本 Tick 从 worker 输入队列取出的命令数／Tick 后排队数，不代表大厅和 IO 队列 |
| broadcasts/payload_bytes | worker 生成的出站消息及 Protobuf 字节数，不含 TCP 头，不等于网卡吞吐 |
| CPU/RSS | `/proc` 每 0.5 秒采样服务器、机器人、MySQL、Redis；CPU 100% 表示一个逻辑核，仅用间隔 >=250ms 的采样计算 CPU，避免 jiffy 量化放大 |
| bytes_sent/received | 机器人 TCP 应用帧字节，包含 18 字节帧头，不包含 IP/TCP 开销 |

机器人使用固定大小的 1ms 分桶直方图，按最近秩计算 P50/P95/P99，报告的是桶上界。
超过 10 秒的样本进入溢出桶，另外保留精确最大值；不无限累积样本。
除 connect/login 外的延迟剔除初始 warmup，包含后续 drain；计数器保留整个生命周期。
Tick CSV 的采样窗口同样从机器人启动加 warmup 起，到机器人退出为止。
在报告中必须同时查看样本数、过期数、各类中断计时数和实际发送量。

`MINIARENA_METRICS_DIR` 开启两个 worker 的原始 CSV（目录必须预先存在），
每 200 Tick 刷盘，正常退出时完成尾部写入。记录行为本身有少量开销，基线和后续对照须一致开启。
报告不会把没有样本的指标记成零延迟；缺失文件、错误、战绩不一致或预算超限会标记失败。
命令总数还要满足：成功写出 = 水位确认 + 超时 + 各类中断计时，防止统计遗漏。

## 证据与验收边界

每个输出目录含场景配置、软硬件信息、编译缓存、Git HEAD/脏状态、源码归档、
服务器/机器人二进制 SHA256、原始 CSV、机器人直方图及计数器、数据库核对、分析 JSON 和日志。
如果测量时尚未提交，必须使用源码归档与二进制摘要定位版本，不能把 parent HEAD 当成实测代码。

预算在运行前写入配置：命令水位 P99 <= 150ms，Tick 计算 P99 <= 25ms，
Tick 起点间隔 P99 <= 60ms，错误为零。它们是此原型的初始验收目标，非行业标准。
预设预算通过也不证明长时间稳定；探索性阶梯单次结果尤其不能外推。

自动核对：机器人登录数、跨房间/倒退 Tick、连续重复结算、连接回收；
DB 战绩条数 == total_games 总和 == 客户端收到的结算数，胜场也一致，NPC 不进入玩家账本；
负载退出后 worker 房间及输入队列归零。
现阶段没有完整大厅/IO 队列、数据库单次提交延迟和全部连接代次的压测级追踪。

```bash
(cd robot && go test -race ./...)
python3 -m unittest discover -s benchmarks -p 'test_*.py'
python3 benchmarks/analyze.py benchmarks/results/my-baseline/pvp-32-r1
```

协议生成器固定为 protobuf v1.36.12。修改 proto 后：

```bash
go install google.golang.org/protobuf/cmd/protoc-gen-go@v1.36.12
cd robot
protoc -I ../proto --go_out=gen --go_opt=paths=source_relative   --go_opt=Mmessages.proto=miniarena-robot/gen ../proto/messages.proto
```

请保证 `protoc-gen-go` 所在目录在 PATH 中。生成文件已经提交，正常构建不需要重新生成。

本阶段结果：[WSL 基线与时间轮修复报告](../docs/benchmarks/stage10a/REPORT.md)，包含成功和失败的原始归档。
