import http from "node:http";
import net from "node:net";
import { readFile } from "node:fs/promises";
import { fileURLToPath } from "node:url";
import { WebSocketServer, WebSocket } from "ws";
import { encodeRequest, decodeResponse, FrameReader } from "./protocol.mjs";
const LIMIT = 256 * 1024;
export function createGateway({
  tcpHost = "127.0.0.1",
  tcpPort = 9000,
  origin,
  maxClients = 128,
} = {}) {
  const assets = {
    "/": ["index.html", "text/html; charset=utf-8"],
    "/app.js": ["app.js", "text/javascript; charset=utf-8"],
    "/style.css": ["style.css", "text/css; charset=utf-8"],
  };
  const server = http.createServer(async (req, res) => {
    const asset = assets[req.url];
    if (req.method !== "GET" || !asset) {
      res.writeHead(404);
      res.end();
      return;
    }
    try {
      const data = await readFile(
        new URL(`./public/${asset[0]}`, import.meta.url),
      );
      res.writeHead(200, {
        "Content-Type": asset[1],
        "Cache-Control": "no-store",
        "X-Content-Type-Options": "nosniff",
        "Content-Security-Policy":
          "default-src 'self'; connect-src 'self'; style-src 'self'; script-src 'self'; frame-ancestors 'none'",
      });
      res.end(data);
    } catch {
      res.writeHead(500);
      res.end();
    }
  });
  const wss = new WebSocketServer({
    noServer: true,
    maxPayload: 16384,
    perMessageDeflate: false,
  });
  server.on("upgrade", (req, socket, head) => {
    const expected = origin ?? `http://127.0.0.1:${server.address().port}`;
    if (
      req.url !== "/ws" ||
      req.headers.origin !== expected ||
      wss.clients.size >= maxClients
    ) {
      socket.end("HTTP/1.1 403 Forbidden\r\nConnection: close\r\n\r\n");
      return;
    }
    wss.handleUpgrade(req, socket, head, (ws) => wss.emit("connection", ws));
  });
  wss.on("connection", (ws) => {
    const tcp = net.createConnection({ host: tcpHost, port: tcpPort });
    let stopped = false,
      connected = false,
      count = 0,
      windowStart = Date.now(),
      alive = true;
    const stop = () => {
      if (stopped) return;
      stopped = true;
      clearTimeout(connectTimer);
      clearInterval(ping);
      tcp.destroy();
      ws.terminate();
    };
    const connectTimer = setTimeout(stop, 5000);
    const ping = setInterval(() => {
      if (!alive) return stop();
      alive = false;
      ws.ping();
    }, 10000);
    ws.on("pong", () => {
      alive = true;
    });
    tcp.on("connect", () => {
      connected = true;
      clearTimeout(connectTimer);
      ws.send(JSON.stringify({ id: 0, data: { status: "connected" } }));
    });
    ws.on("message", (data, binary) => {
      try {
        if (binary || !connected) throw Error("Not ready");
        if (Date.now() - windowStart >= 1000) {
          windowStart = Date.now();
          count = 0;
        }
        if (++count > 100) throw Error("Rate limit");
        const bytes = encodeRequest(JSON.parse(data.toString()));
        if (tcp.writableLength + bytes.length > LIMIT)
          throw Error("TCP backlog");
        tcp.write(bytes);
      } catch {
        stop();
      }
    });
    const reader = new FrameReader();
    tcp.on("data", (chunk) => {
      try {
        reader.push(chunk, (bytes) => {
          if (stopped) return;
          const data = JSON.stringify(decodeResponse(bytes));
          if (ws.bufferedAmount + Buffer.byteLength(data) > LIMIT)
            throw Error("WebSocket backlog");
          ws.send(data, (err) => {
            if (err) stop();
          });
        });
      } catch {
        stop();
      }
    });
    tcp.on("error", stop);
    tcp.on("close", stop);
    ws.on("error", stop);
    ws.on("close", stop);
  });
  return {
    server,
    wss,
    async close() {
      for (const ws of wss.clients) ws.terminate();
      await new Promise((resolve) => wss.close(resolve));
      await new Promise((resolve) => server.close(resolve));
    },
  };
}
if (process.argv[1] === fileURLToPath(import.meta.url)) {
  const port = Number(process.env.WEB_PORT ?? 8080),
    host = process.env.WEB_HOST ?? "127.0.0.1";
  const gateway = createGateway({
    tcpHost: process.env.TCP_HOST ?? "127.0.0.1",
    tcpPort: Number(process.env.TCP_PORT ?? 9000),
    origin: process.env.WEB_ORIGIN ?? `http://127.0.0.1:${port}`,
  });
  gateway.server.listen(port, host, () =>
    console.log(`MiniArena web: http://${host}:${port}`),
  );
  for (const signal of ["SIGINT", "SIGTERM"])
    process.on(signal, () => gateway.close().then(() => process.exit(0)));
}
