import test from "node:test";
import assert from "node:assert/strict";
import net from "node:net";
import { once } from "node:events";
import { WebSocket } from "ws";
import { createGateway } from "../server.mjs";
import {
  encodeRequest,
  frame,
  FrameReader,
  type,
  decodeResponse,
} from "../protocol.mjs";
const pause = (ms) => new Promise((r) => setTimeout(r, ms));
test("uint64 NPC and session IDs retain every bit", () => {
  const value = "18446744073709551615";
  const bytes = encodeRequest({
    id: 4002,
    sequence: value,
    data: { targetId: value },
  });
  assert.equal(bytes.readBigUInt64BE(10).toString(), value);
  assert.equal(
    type("PlayerAttackRequest").decode(bytes.subarray(18)).targetId.toString(),
    value,
  );
  assert.throws(() =>
    encodeRequest({
      id: 4002,
      sequence: "1",
      data: { targetId: Number(value) },
    }),
  );
  assert.throws(() =>
    encodeRequest({ id: 4002, sequence: "18446744073709551616", data: {} }),
  );
  const t = type("BattleStateNotify");
  const msg = t.fromObject({ players: [{ entityId: value, entityKind: 2 }] });
  assert.equal(
    decodeResponse(frame(4004, 1, t.encode(msg).finish())).data.players[0]
      .entityId,
    value,
  );
});
test("TCP parser handles bytewise fragmentation, coalescing and invalid lengths", () => {
  const a = frame(1102, 1, Buffer.alloc(0)),
    b = frame(1102, 2, Buffer.alloc(0)),
    reader = new FrameReader(),
    got = [];
  for (const byte of a) reader.push(Buffer.from([byte]), (f) => got.push(f));
  reader.push(Buffer.concat([a, b]), (f) => got.push(f));
  assert.equal(got.length, 3);
  assert.equal(reader.buffer.length, 0);
  for (const size of [0, 17, 65555, 0xffffffff]) {
    const header = Buffer.alloc(4);
    header.writeUInt32BE(size);
    assert.throws(() => new FrameReader().push(header, () => {}));
  }
});
async function fixture(t, handler, options = {}) {
  const peers = new Set();
  const backend = net.createServer((s) => {
    peers.add(s);
    s.on("error", () => {});
    s.on("close", () => peers.delete(s));
    handler(s);
  });
  backend.listen(0, "127.0.0.1");
  await once(backend, "listening");
  const gateway = createGateway({
    tcpPort: backend.address().port,
    ...options,
  });
  gateway.server.listen(0, "127.0.0.1");
  await once(gateway.server, "listening");
  t.after(async () => {
    await gateway.close();
    for (const s of peers) s.destroy();
    await new Promise((r) => backend.close(r));
  });
  const origin = `http://127.0.0.1:${gateway.server.address().port}`;
  return { origin, url: origin.replace("http", "ws") + "/ws", gateway, peers };
}
function open(url, origin) {
  return new WebSocket(url, { origin });
}
test("real WebSocket request translates and split TCP reply returns JSON", async (t) => {
  let request;
  const f = await fixture(t, (s) => {
    const parser = new FrameReader();
    s.on("data", (chunk) =>
      parser.push(chunk, (bytes) => {
        request = type("LoginRequest").decode(bytes.subarray(18));
        const tp = type("LoginResponse");
        const out = frame(
          1002,
          0,
          tp
            .encode(
              tp.fromObject({
                sessionId: "18446744073709551615",
                playerId: "7",
              }),
            )
            .finish(),
        );
        s.write(out.subarray(0, 3));
        setTimeout(() => s.write(out.subarray(3)), 5);
      }),
    );
  });
  const ws = open(f.url, f.origin);
  const messages = [];
  ws.on("message", (bytes) => messages.push(JSON.parse(bytes)));
  await once(ws, "open");
  while (!messages.length) await pause(5);
  ws.send(
    JSON.stringify({
      id: 1001,
      sequence: "1",
      data: { username: "demo", password: "pw" },
    }),
  );
  while (messages.length < 2) await pause(5);
  assert.equal(request.username, "demo");
  assert.equal(messages[1].data.sessionId, "18446744073709551615");
  ws.close();
  await once(ws, "close");
  for (let i = 0; i < 20 && f.peers.size; i++) await pause(5);
  assert.equal(f.peers.size, 0);
  const response = await fetch(f.origin);
  assert.equal(response.status, 200);
  assert.match(
    response.headers.get("content-security-policy"),
    /frame-ancestors/,
  );
  assert.equal((await fetch(f.origin + "/server.mjs")).status, 404);
});
test("cross-origin upgrades are rejected before TCP connection", async (t) => {
  const f = await fixture(t, () => assert.fail("Unexpected TCP connection"));
  const ws = open(f.url, "http://untrusted.example");
  const [error] = await once(ws, "error");
  assert.match(error.message, /403/);
});
test("oversized messages and malformed requests close both sides", async (t) => {
  for (const payload of [
    "x".repeat(17000),
    JSON.stringify({ id: 999, sequence: "1", data: {} }),
  ]) {
    const f = await fixture(t, () => {});
    const ws = open(f.url, f.origin);
    ws.on("error", () => {});
    await once(ws, "open");
    await once(ws, "message");
    const closed = once(ws, "close");
    ws.send(payload);
    await closed;
    for (let i = 0; i < 20 && f.peers.size; i++) await pause(5);
    assert.equal(f.peers.size, 0);
  }
});
test("admission limit rejects extra clients", async (t) => {
  const f = await fixture(t, () => {}, { maxClients: 1 });
  const first = open(f.url, f.origin);
  await once(first, "open");
  const second = open(f.url, f.origin);
  const [error] = await once(second, "error");
  assert.match(error.message, /403/);
  first.close();
});
