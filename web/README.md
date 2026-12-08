# MiniArena 浏览器客户端与网关

浏览器 Canvas → WebSocket JSON → Node.js 网关 → TCP/Protobuf → C++ 权威战斗。
网关不计算移动、伤害、AI 或胜负。每个 WebSocket 对应一个独立 TCP 连接。

## 在当前 WSL 环境启动临时演示

已准备 Node 22（`~/.local/node/bin`）、MySQL 服务端/命令行工具和 Redis。
在 WSL 执行：

```bash
cd /home/gary/projects/miniarena
export PATH="$HOME/.local/node/bin:$PATH"
cmake --build build/dev -j 4
cd web && npm ci && cd ..
python3 tests/run_web_e2e.py --demo
```

打开 **http://127.0.0.1:18080**。用独立标签页、不同账号登录；首次登录自动创建账号。
PvE 至少 2 人、最多 4 人，PvP 必须 4 人。每个玩家选择同一模式并点击「开始匹配」，
进入房间后自动准备。不要使用浏览器的「复制标签页」功能，它可能复制 sessionStorage 会话。

- WASD / 方向键移动，J 普通攻击，1/2/3 释放技能。
- 点击敌人锁定；没有有效锁定目标时自动选择最近的存活敌人。
- 切换窗口或隐藏页面时发送停止移动；客户端没有位移预测，位置来自服务器。
- 「断线重连演示」会断开自己的连接并自动重连；刷新页面也会使用当前标签页保存的会话恢复。
- 心跳每 2 秒发送；断线最多尝试约 25 秒，低于服务器 30 秒会话恢复期限。
- 窄屏布局已检查，但当前战斗输入需要键盘，尚未提供手机触控摇杆。

演示使用临时数据目录和独立端口：MySQL 13307、Redis 16379、游戏 19000、Web 18080。
脚本拒绝已被占用的端口。Ctrl+C 停止所启动的进程并清理临时数据库；**演示战绩不持久保存**。
默认演示每场 1200 Tick（60 秒模拟时间）。

## 接入已有开发服务器

先运行已配置好 MySQL/Redis 的 C++ 服务器，然后在 `web/` 执行 `npm start`，
打开 **http://127.0.0.1:8080**。默认 TCP 上游为 `127.0.0.1:9000`。
依赖使用 `package-lock.json` 固定，Node.js 要求 22 或以上；浏览器不依赖 CDN。

| 网关环境变量 | 默认值 | 含义 |
|---|---|---|
| WEB_HOST | 127.0.0.1 | HTTP/WS 监听地址 |
| WEB_PORT | 8080 | 页面和 WS 共用端口 |
| WEB_ORIGIN | http://127.0.0.1:8080 | 精确允许的浏览器 Origin，跟随配置的 WEB_PORT |
| TCP_HOST | 127.0.0.1 | 固定的游戏服务器地址 |
| TCP_PORT | 9000 | 游戏 TCP 端口 |

C++ 新增 `MINIARENA_PORT`、`MINIARENA_MYSQL_PORT`、`MINIARENA_REDIS_PORT`、
`MINIARENA_MYSQL_USER`、`MINIARENA_MYSQL_PASS`、`MINIARENA_MYSQL_DB`、
`MINIARENA_BATTLE_TICKS` 环境变量，其默认值保持原有开发配置。
非法端口和 Tick 配置在启动时被拒绝。C++ TCP 监听范围仍沿用原有实现，
网关默认绑定回环地址不等于游戏 TCP 端口也已限制为回环地址。

## 协议与边界

浏览器发送 `{id, sequence, data}`，例如：

```json
{"id":4002,"sequence":"42","data":{"targetId":"9223372036854775808"}}
```

所有 uint64 字段和 sequence 使用十进制字符串，禁止先转为 JavaScript Number。
网关加载仓库的 `proto/messages.proto`，通过 protobufjs 编解码，JSON 字段用 camelCase。
每条 TCP 帧使用原有 18 字节大端头。网关发出的 `id=0` 表示 TCP 上游已连接，随后才发送登录/重连。
`ReconnectResponse` 增加 `state` 和 `room_id`，客户端按服务器返回的 lobby/room/battle/settlement 恢复界面。

边界：最多 128 个 WebSocket、每条入站消息 16 KiB、每连接每秒 100 条消息、
每方向待发送队列检查上限 256 KiB、TCP 建连超时 5 秒；非法帧或超限关闭双端。
这些是网关局部约束，不代表整个 C++ 服务所有队列均已限流，也不代表测得的并发容量。

这是开发演示，尚未完成公网 HTTPS/WSS 部署和正式账号安全改造。
现有服务端密码存储与会话鉴权沿用原型实现。结算断线后的历史结果补发、服务重启后的会话恢复、
客户端插值/预测、技能范围提示和移动端触控仍待后续工作。

## 验证

```bash
cd web
npm ci
npm test
npm run format:check
npx playwright install chromium  # Linux 环境可能还需要 playwright install-deps chromium
cd ..
python3 tests/run_web_e2e.py
```

端到端测试自动创建临时 MySQL/Redis，启动真实 C++ 服务与网关；自动操纵浏览器进行
PvE 登录、匹配、移动、技能、断线重连与结算，再用 4 个 WebSocket 客户端完成 PvP。
最后直接查询数据库，检查 2 场对局、6 条人类战绩和累计 total_games=6。
测试对局为 200 Tick，仅为缩短回归时间，不用于性能结论。
截图输出到忽略提交的 `web/test-results/`。

本机实际使用 Windows 已安装的 Chrome 158 与 Node 24 驱动浏览器测试，
网关使用 WSL Node 22.23.5。可复现命令（WSL）：

```bash
export PATH="$HOME/.local/node/bin:$PATH"
export MINIARENA_E2E_NODE='/mnt/c/Program Files/nodejs/node.exe'
export BROWSER_EXECUTABLE='C:/Program Files/Google/Chrome/Application/chrome.exe'
export WSLENV=BROWSER_EXECUTABLE
python3 tests/run_web_e2e.py
```

也可直接使用 Linux Node + Playwright 下载的 Chromium，省略以上三个浏览器相关变量。

参考接口：[ws](https://github.com/websockets/ws/blob/master/doc/ws.md)、
[protobufjs 转换选项](https://protobufjs.github.io/protobuf.js/IConversionOptions.html)。
