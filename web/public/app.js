const $ = (id) => document.getElementById(id),
  canvas = $("arena"),
  ctx = canvas.getContext("2d");
let socket,
  connected = false,
  phase = "offline",
  sequence = 0n,
  retryTimer,
  retryUntil = 0,
  attempts = 0;
let identity;
try {
  identity = JSON.parse(sessionStorage.getItem("miniarena.identity") || "null");
} catch {}
let room = "0",
  entities = [],
  tick = 0,
  target = null,
  camera = { x: 0, y: 0 },
  lastMove = "",
  loginPending = null,
  handshakeTimer;
const keys = new Set();
function log(text) {
  const li = document.createElement("li"),
    time = document.createElement("time");
  time.textContent = new Date().toLocaleTimeString();
  li.append(time, document.createTextNode(text));
  $("events").prepend(li);
  while ($("events").children.length > 30) $("events").lastChild.remove();
}
function status(text) {
  $("status").textContent = text;
}
function setPhase(value) {
  phase = value;
  $("match").disabled = value !== "lobby";
  $("mode").disabled = value !== "lobby";
  $("cancel").hidden = value !== "matching";
  $("disconnect").disabled = !connected || !identity;
  $("loginButton").disabled =
    !connected || !!identity || value === "authenticating";
  $("login").hidden = !!identity;
  $("identity").hidden = !identity;
  $("identity").textContent = identity
    ? `已登录 · ${identity.username} / #${identity.playerId}`
    : "";
}
function overlay(title, detail) {
  $("overlay").hidden = false;
  $("overlay").replaceChildren();
  const a = document.createElement("strong"),
    b = document.createElement("span");
  a.textContent = title;
  b.textContent = detail;
  $("overlay").append(a, b);
}
function send(id, data = {}) {
  if (!connected || socket.readyState !== WebSocket.OPEN) return false;
  if (socket.bufferedAmount > 65536) {
    socket.close();
    return false;
  }
  socket.send(JSON.stringify({ id, sequence: String(++sequence), data }));
  return true;
}
function save() {
  if (identity)
    sessionStorage.setItem("miniarena.identity", JSON.stringify(identity));
  else sessionStorage.removeItem("miniarena.identity");
}
function connect() {
  clearTimeout(retryTimer);
  const ws = new WebSocket(
    `${location.protocol === "https:" ? "wss:" : "ws:"}//${location.host}/ws`,
  );
  socket = ws;
  sequence = 0n;
  $("connection").textContent = identity ? "正在恢复连接" : "连接中";
  clearTimeout(handshakeTimer);
  handshakeTimer = setTimeout(() => ws.close(), 7000);
  ws.onmessage = (event) => {
    if (socket !== ws) return;
    try {
      handle(JSON.parse(event.data));
    } catch (error) {
      log(`消息处理失败：${error.message}`);
      ws.close();
    }
  };
  ws.onerror = () => {};
  ws.onclose = () => {
    if (socket !== ws) return;
    clearTimeout(handshakeTimer);
    connected = false;
    loginPending = null;
    keys.clear();
    lastMove = "";
    setPhase("offline");
    $("lamp").className = "";
    $("connection").textContent = "连接已断开";
    if (!retryUntil) retryUntil = Date.now() + 25000;
    if (Date.now() < retryUntil) {
      status("正在尝试重新连接…");
      retryTimer = setTimeout(connect, Math.min(500 * 2 ** attempts++, 3000));
    } else {
      identity = null;
      save();
      status("重连超时，请刷新页面后重新登录。");
      overlay("连接中断", "刷新页面重新连接");
      setPhase("offline");
    }
  };
}
function handle({ id, data: d }) {
  if (id === 0) {
    connected = true;
    $("lamp").className = "online";
    $("connection").textContent = "已连接";
    if (identity) {
      setPhase("reconnecting");
      status("正在恢复会话…");
      send(5001, {
        sessionId: identity.sessionId,
        playerId: identity.playerId,
        roomId: identity.roomId || "0",
      });
    } else {
      clearTimeout(handshakeTimer);
      retryUntil = 0;
      attempts = 0;
      setPhase("connected");
      status("请登录，首次登录会创建账号。");
    }
    return;
  }
  if (id === 1002) {
    clearTimeout(handshakeTimer);
    loginPending = null;
    if (d.errorCode) {
      status(d.errorMsg || `登录失败 ${d.errorCode}`);
      identity = null;
      save();
      setPhase("connected");
      return;
    }
    identity = {
      sessionId: d.sessionId,
      playerId: d.playerId,
      username: $("username").value.trim(),
      roomId: "0",
    };
    save();
    $("password").value = "";
    setPhase("lobby");
    status("已进入大厅。");
    log("登录成功");
    return;
  }
  if (id === 2002) {
    if (d.errorCode) {
      setPhase("lobby");
      status(`匹配失败 ${d.errorCode}`);
    } else {
      setPhase("matching");
      status("匹配中，请等待其他玩家…");
      overlay(
        "正在寻找队友",
        Number($("mode").value) === 2
          ? "合作模式至少两人开始"
          : "PvP 需要四名玩家",
      );
    }
    return;
  }
  if (id === 2004) {
    room = d.roomId;
    identity.roomId = room;
    save();
    setPhase("room");
    status("匹配成功，正在进入房间…");
    send(3001, { roomId: room, sessionId: identity.sessionId });
    return;
  }
  if (id === 3002) {
    if (d.errorCode) {
      status(`进入房间失败 ${d.errorCode}`);
      return;
    }
    send(3003);
    status("已准备，等待其他玩家…");
    return;
  }
  if (id === 3004) {
    room = d.roomId;
    entities = [];
    target = null;
    lastMove = "";
    setPhase("battle");
    $("result").hidden = true;
    $("overlay").hidden = true;
    status("战斗开始");
    log(d.mode === 2 ? "合作 PvE 开始" : "2v2 PvP 开始");
    return;
  }
  if (id === 4004 || id === 5003) {
    room = d.roomId;
    if (identity.roomId !== room) {
      identity.roomId = room;
      save();
    }
    entities = d.players;
    tick = Number(d.tick ?? d.currentTick);
    setPhase("battle");
    $("overlay").hidden = true;
    $("result").hidden = true;
    const me = entities.find((e) => e.entityId === identity.playerId);
    if (me) {
      camera.x = me.positionX;
      camera.y = me.positionY;
    }
    $("arenaTitle").textContent = d.mode === 2 ? "合作 PvE" : "团队 PvP · 2v2";
    $("score").textContent =
      d.mode === 2
        ? `${d.remainingEnemies} 敌人`
        : `${d.team1Score} : ${d.team2Score}`;
    $("wave").textContent =
      d.mode === 2
        ? `第 ${d.wave} / ${d.totalWaves} 波${d.bossAlive ? " · Boss 来袭" : ""}`
        : me
          ? `你在 ${me.teamId} 队`
          : "";
    $("tick").textContent = `Tick ${tick}`;
    $("remaining").textContent =
      `${Math.ceil(Number(d.remainingTicks) / 20)} 秒`;
    status(
      me?.alive
        ? "WASD 移动 · J 攻击 · 1/2/3 技能"
        : me?.respawnTicks
          ? `${(me.respawnTicks / 20).toFixed(1)} 秒后复活`
          : "你已倒下，等待队友完成战斗",
    );
    return;
  }
  if (id === 5002) {
    clearTimeout(handshakeTimer);
    if (d.errorCode && d.errorCode !== 40001) {
      identity = null;
      save();
      setPhase("connected");
      status(d.errorMsg || "会话已过期，请重新登录");
      overlay("会话已结束", "请重新登录");
      retryUntil = 0;
      attempts = 0;
      return;
    }
    retryUntil = 0;
    attempts = 0;
    room = d.roomId || "0";
    identity.roomId = room;
    save();
    setPhase(d.state || "lobby");
    lastMove = "";
    if (phase === "room")
      send(3001, { roomId: room, sessionId: identity.sessionId });
    else if (phase === "battle") {
      overlay("恢复战斗中", "正在等待服务器快照");
    } else if (phase === "settlement") {
      overlay("战斗已结束", "正在等待结算确认");
    } else {
      entities = [];
      overlay("已回到大厅", "选择模式开始下一场战斗");
    }
    status("会话已恢复");
    log("断线重连成功");
    return;
  }
  if (id === 4005) {
    log(
      d.entityKind === 0
        ? `玩家 #${d.playerId} 倒下`
        : `${d.entityKind === 2 ? "Boss" : "怪物"} 被击败`,
    );
    return;
  }
  if (id === 6001) {
    setPhase("settlement");
    keys.clear();
    const reasons = {
      1: "达到击杀目标",
      2: "时间结束",
      3: "战斗终止",
      4: "副本通关",
      5: "队伍团灭",
    };
    overlay(reasons[d.finishReason] || "战斗结束", "正在接收结算");
    log(reasons[d.finishReason] || "战斗结束");
    return;
  }
  if (id === 6002) {
    setPhase("lobby");
    room = "0";
    identity.roomId = "0";
    save();
    $("result").hidden = false;
    $("result").textContent =
      `${d.won ? "胜利" : "本场结束"} · 击杀 ${d.kills} / 死亡 ${d.deaths} · 伤害 ${d.damageDealt} · 排名 ${d.rank}`;
    overlay(d.won ? "胜利！" : "本场结束", "可在大厅再次匹配");
    status("结算已确认，可以再次匹配。");
    return;
  }
}
$("login").onsubmit = (e) => {
  e.preventDefault();
  if (!connected || identity || loginPending) return;
  loginPending = true;
  setPhase("authenticating");
  status("登录中…");
  send(1001, {
    username: $("username").value.trim(),
    password: $("password").value,
  });
  handshakeTimer = setTimeout(() => socket.close(), 7000);
};
$("match").onclick = () => {
  if (phase !== "lobby") return;
  setPhase("joining");
  send(2001, { mode: Number($("mode").value) });
};
$("cancel").onclick = () => {
  send(2003);
  setPhase("lobby");
  status("已取消匹配");
  overlay("准备好了吗？", "选择模式重新匹配");
};
$("disconnect").onclick = () => {
  status("主动断开，稍后自动重连…");
  socket.close();
};
$("mode").onchange = () => {
  $("modeHint").textContent =
    $("mode").value === "2"
      ? "三波敌人，最终迎战 Boss。至少两人开始。"
      : "四人两队，10 次击杀获胜；死亡后 3 秒复活。";
};
function getTarget() {
  const me = entities.find((e) => e.entityId === identity?.playerId);
  if (!me || !me.alive) return null;
  const enemies = entities.filter(
    (e) => e.alive && e.teamId !== me.teamId && e.entityId !== me.entityId,
  );
  return (
    enemies.find((e) => e.entityId === target) ||
    enemies.sort(
      (a, b) =>
        Math.hypot(a.positionX - me.positionX, a.positionY - me.positionY) -
        Math.hypot(b.positionX - me.positionX, b.positionY - me.positionY),
    )[0]
  );
}
function action(key) {
  if (phase !== "battle") return;
  const enemy = getTarget();
  if (!enemy) return;
  target = enemy.entityId;
  if (key === "j") send(4002, { targetId: target });
  else
    send(4003, {
      skillId: Number(key),
      targetId: target,
      targetX: enemy.positionX,
      targetY: enemy.positionY,
    });
}
window.addEventListener("keydown", (e) => {
  if (["INPUT", "SELECT", "TEXTAREA"].includes(document.activeElement.tagName))
    return;
  const key = e.key.toLowerCase();
  if (
    [
      "w",
      "a",
      "s",
      "d",
      "arrowup",
      "arrowleft",
      "arrowdown",
      "arrowright",
      "j",
      "1",
      "2",
      "3",
    ].includes(key)
  ) {
    e.preventDefault();
    keys.add(key);
    if (!e.repeat && ["j", "1", "2", "3"].includes(key)) action(key);
  }
});
window.addEventListener("keyup", (e) => keys.delete(e.key.toLowerCase()));
function stopMove() {
  keys.clear();
  lastMove = "";
  if (phase === "battle") send(4001, { directionX: 0, directionY: 0 });
}
window.addEventListener("blur", stopMove);
document.addEventListener("visibilitychange", () => {
  if (document.hidden) stopMove();
});
setInterval(() => {
  if (phase !== "battle") return;
  const x =
      Number(keys.has("d") || keys.has("arrowright")) -
      Number(keys.has("a") || keys.has("arrowleft")),
    y =
      Number(keys.has("s") || keys.has("arrowdown")) -
      Number(keys.has("w") || keys.has("arrowup"));
  const next = `${x},${y}`;
  if (next !== lastMove && send(4001, { directionX: x, directionY: y }))
    lastMove = next;
}, 50);
setInterval(() => {
  if (connected) send(1101, { clientTimeMs: String(Date.now()) });
}, 2000);
canvas.onclick = (e) => {
  const rect = canvas.getBoundingClientRect(),
    x = ((e.clientX - rect.left) * canvas.width) / rect.width,
    y = ((e.clientY - rect.top) * canvas.height) / rect.height;
  const me = entities.find((p) => p.entityId === identity?.playerId);
  let closest = 35;
  for (const p of entities) {
    if (!p.alive || p.teamId === me?.teamId) continue;
    const d = Math.hypot(
      p.positionX - camera.x + 500 - x,
      p.positionY - camera.y + 320 - y,
    );
    if (d < closest) {
      target = p.entityId;
      closest = d;
    }
  }
};
function draw() {
  ctx.fillStyle = "#0e1b21";
  ctx.fillRect(0, 0, 1000, 640);
  ctx.strokeStyle = "#20353d";
  ctx.lineWidth = 1;
  for (let x = ((-camera.x % 50) + 50) % 50; x < 1000; x += 50) {
    ctx.beginPath();
    ctx.moveTo(x, 0);
    ctx.lineTo(x, 640);
    ctx.stroke();
  }
  for (let y = ((-camera.y % 50) + 50) % 50; y < 640; y += 50) {
    ctx.beginPath();
    ctx.moveTo(0, y);
    ctx.lineTo(1000, y);
    ctx.stroke();
  }
  const me = entities.find((e) => e.entityId === identity?.playerId);
  for (const e of entities) {
    const x = e.positionX - camera.x + 500,
      y = e.positionY - camera.y + 320,
      r = e.entityKind === 2 ? 25 : 15;
    ctx.globalAlpha = e.alive ? 1 : 0.3;
    const color =
      e.entityKind === 2
        ? "#f5c36b"
        : e.teamId === me?.teamId
          ? "#bde58a"
          : "#f49c8e";
    ctx.fillStyle = color;
    ctx.beginPath();
    ctx.arc(x, y, r, 0, Math.PI * 2);
    ctx.fill();
    if (e.entityId === target || e.entityId === identity?.playerId) {
      ctx.strokeStyle = e.entityId === target ? "#ffffff" : "#bde58a";
      ctx.lineWidth = 2;
      ctx.beginPath();
      ctx.arc(x, y, r + 6, 0, Math.PI * 2);
      ctx.stroke();
    }
    ctx.fillStyle = "#263c43";
    ctx.fillRect(x - 25, y - r - 15, 50, 5);
    ctx.fillStyle = color;
    ctx.fillRect(
      x - 25,
      y - r - 15,
      (50 * Math.max(0, e.hp)) / Math.max(1, e.maxHp),
      5,
    );
    ctx.fillStyle = "#eaf2ee";
    ctx.font = "12px system-ui";
    ctx.textAlign = "center";
    ctx.fillText(
      e.entityKind === 2
        ? "BOSS"
        : e.entityKind === 1
          ? "怪物"
          : e.entityId === identity?.playerId
            ? "你"
            : `#${e.playerId}`,
      x,
      y + r + 21,
    );
    ctx.globalAlpha = 1;
  }
  requestAnimationFrame(draw);
}
setPhase("offline");
draw();
connect();
