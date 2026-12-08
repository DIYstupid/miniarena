import assert from "node:assert/strict";
import { WebSocket } from "ws";
import { chromium } from "playwright";
import { mkdir } from "node:fs/promises";
import { fileURLToPath } from "node:url";
const base = process.env.TEST_WEB_URL ?? "http://127.0.0.1:18080";
const pause = (ms) => new Promise((r) => setTimeout(r, ms));
class Player {
  messages = [];
  seq = 0n;
  async connect() {
    this.ws = new WebSocket(base.replace("http", "ws") + "/ws", {
      origin: base,
    });
    this.ws.on("error", () => {});
    this.ws.on("message", (b) => this.messages.push(JSON.parse(b)));
    await this.take(0);
    clearInterval(this.heartbeat);
    this.heartbeat = setInterval(() => {
      if (this.ws.readyState === WebSocket.OPEN)
        this.send(1101, { clientTimeMs: String(Date.now()) });
    }, 1500);
  }
  send(id, data = {}) {
    this.ws.send(JSON.stringify({ id, sequence: String(++this.seq), data }));
  }
  async take(id, predicate = () => true, timeout = 15000) {
    const until = Date.now() + timeout;
    while (Date.now() < until) {
      const i = this.messages.findIndex(
        (m) => m.id === id && predicate(m.data),
      );
      if (i >= 0) return this.messages.splice(i, 1)[0].data;
      await pause(10);
    }
    throw Error(
      `Timed out waiting for ${id}; received ${this.messages.map((m) => m.id).filter((id) => id !== 4004)}; latest tick ${this.messages.filter((m) => m.id === 4004).at(-1)?.data.tick}`,
    );
  }
  async login(name) {
    await this.connect();
    this.send(1001, { username: name, password: "demo-password" });
    this.identity = await this.take(1002);
    assert.equal(this.identity.errorCode, 0);
  }
  async enter() {
    const match = await this.take(2004);
    this.room = match.roomId;
    this.send(3001, { roomId: this.room, sessionId: this.identity.sessionId });
    assert.equal((await this.take(3002)).errorCode, 0);
    this.send(3003);
    await this.take(3004);
    return this.take(4004);
  }
  close() {
    clearInterval(this.heartbeat);
    this.ws?.terminate();
  }
}
const all = [];
let browser;
try {
  // Browser itself logs in/matches/moves, receives NPC IDs and reconnects to the same room.
  browser = await chromium.launch({
    headless: true,
    executablePath: process.env.BROWSER_EXECUTABLE || undefined,
  });
  const page = await browser.newPage({
    viewport: { width: 1440, height: 1050 },
  });
  const errors = [];
  page.on("pageerror", (e) => errors.push(e.message));
  const wire = [],
    sent = [];
  page.on("websocket", (ws) => {
    ws.on("framereceived", (e) => {
      try {
        wire.push(JSON.parse(e.payload));
      } catch {}
    });
    ws.on("framesent", (e) => {
      try {
        sent.push(JSON.parse(e.payload));
      } catch {}
    });
  });
  await page.goto(base);
  await page.locator("#loginButton").waitFor();
  await page.waitForFunction(
    () => !document.getElementById("loginButton").disabled,
  );
  await page.fill("#username", "browser-player");
  await page.fill("#password", "demo-password");
  await page.click("#loginButton");
  await page.waitForFunction(() => !document.getElementById("match").disabled);
  const ally = new Player();
  all.push(ally);
  await ally.login("browser-ally");
  ally.send(2001, { mode: 2 });
  await page.click("#match");
  const allyState = await ally.enter();
  assert.equal(allyState.mode, 2);
  await page.waitForFunction(
    () => document.getElementById("arenaTitle").textContent === "合作 PvE",
  );
  const state = wire.find((m) => m.id === 4004)?.data;
  assert.ok(state);
  assert.ok(state.players.some((p) => BigInt(p.entityId) >= 2n ** 63n));
  const identity = JSON.parse(
    await page.evaluate(() => sessionStorage.getItem("miniarena.identity")),
  );
  const before = state.players.find((p) => p.playerId === identity.playerId);
  await page.locator("canvas").click({ position: { x: 20, y: 20 } });
  await page.keyboard.down("s");
  await page.waitForTimeout(250);
  await page.keyboard.up("s");
  await page.waitForTimeout(100);
  const after = wire
    .filter((m) => m.id === 4004)
    .at(-1)
    .data.players.find((p) => p.playerId === identity.playerId);
  assert.ok(
    after.positionY > before.positionY,
    "browser key input reaches authoritative simulation",
  );
  await page.keyboard.press("3");
  await page.waitForTimeout(100);
  assert.ok(
    sent.some((m) => m.id === 4003 && BigInt(m.data.targetId) >= 2n ** 63n),
    "browser skill targets NPC without rounding",
  );
  await mkdir(new URL("../test-results/", import.meta.url), {
    recursive: true,
  });
  await page.screenshot({
    path: fileURLToPath(new URL("../test-results/pve.png", import.meta.url)),
  });
  await page.click("#disconnect");
  await page.waitForFunction(() =>
    document.getElementById("events").textContent.includes("断线重连成功"),
  );
  await page.waitForFunction(
    () => !document.getElementById("overlay").hidden === false,
  );
  assert.ok(wire.some((m) => m.id === 5003 && m.data.roomId === ally.room));
  // Basic attack plus skill from a protocol client use high-bit NPC target IDs.
  const live = await ally.take(4004);
  const npc = live.players.find((p) => p.entityKind !== 0 && p.alive);
  assert.ok(npc);
  ally.send(4002, { targetId: npc.entityId });
  ally.send(4003, {
    skillId: 3,
    targetId: npc.entityId,
    targetX: npc.positionX,
    targetY: npc.positionY,
  });
  await ally.take(4004, (s) =>
    s.players.some((p) => p.entityId === npc.entityId && p.hp < npc.hp),
  );
  const settlement = await ally.take(6002);
  assert.equal(settlement.playerId, ally.identity.playerId);
  await page.waitForFunction(
    () => !document.getElementById("result").hidden,
    {},
    { timeout: 15000 },
  );
  await page.setViewportSize({ width: 390, height: 844 });
  assert.ok(
    await page.evaluate(
      () => document.documentElement.scrollWidth <= innerWidth,
    ),
    "narrow layout must not overflow horizontally",
  );
  await page.screenshot({
    path: fileURLToPath(new URL("../test-results/mobile.png", import.meta.url)),
    fullPage: true,
  });
  assert.equal(errors.length, 0, errors.join("\n"));
  console.log(
    "PASS browser PvE: login, match, keyboard movement, NPC identity, reconnect, settlement",
  );
  // A fresh socket restores a settled session to lobby, not a stale battle screen.
  ally.close();
  await pause(100);
  ally.messages = [];
  await ally.connect();
  ally.send(5001, {
    sessionId: ally.identity.sessionId,
    playerId: ally.identity.playerId,
    roomId: ally.room,
  });
  const restored = await ally.take(5002);
  assert.equal(restored.errorCode, 0);
  assert.equal(restored.state, "lobby");
  assert.equal(restored.roomId, "0");
  // Four real WebSocket clients exercise separate PvP queue and full-room ready/start.
  const team = [];
  for (let i = 0; i < 4; i++) {
    const p = new Player();
    all.push(p);
    team.push(p);
    await p.login(`pvp-${i}`);
    p.send(2001, { mode: 1 });
  }
  const states = await Promise.all(team.map((p) => p.enter()));
  for (const s of states) assert.equal(s.mode, 1);
  assert.equal(new Set(team.map((p) => p.room)).size, 1);
  assert.notEqual(team[0].room, ally.room);
  const results = await Promise.all(team.map((p) => p.take(6002)));
  for (const r of results) assert.equal(r.won, false);
  console.log(
    "PASS PvP: four-player match, teams, timeout draw, four settlements; post-settlement reconnect returns lobby",
  );
} finally {
  for (const p of all) p.close();
  await browser?.close();
}
