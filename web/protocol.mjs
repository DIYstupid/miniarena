import protobuf from "protobufjs";
import { fileURLToPath } from "node:url";
export const requests = {
  1001: "LoginRequest",
  1101: "HeartbeatRequest",
  2001: "MatchStartRequest",
  2003: "MatchCancelRequest",
  3001: "EnterRoomRequest",
  3003: "PlayerReadyRequest",
  4001: "PlayerMoveRequest",
  4002: "PlayerAttackRequest",
  4003: "PlayerSkillRequest",
  5001: "ReconnectRequest",
};
export const responses = {
  1002: "LoginResponse",
  1102: "HeartbeatResponse",
  2002: "MatchStartResponse",
  2004: "MatchSuccessNotify",
  3002: "EnterRoomResponse",
  3004: "BattleStartNotify",
  4004: "BattleStateNotify",
  4005: "PlayerDeathNotify",
  5002: "ReconnectResponse",
  5003: "BattleSnapshotNotify",
  6001: "BattleEndNotify",
  6002: "BattleSettlementNotify",
};
const root = protobuf.loadSync(
  fileURLToPath(new URL("../proto/messages.proto", import.meta.url)),
);
export const HEADER = 18,
  MAX_FRAME = HEADER + 65536;
export function type(name) {
  return root.lookupType(`miniarena.${name}`);
}
export function encodeRequest(message) {
  if (
    !message ||
    !requests[message.id] ||
    !/^[0-9]{1,20}$/.test(message.sequence) ||
    typeof message.sequence !== "string"
  )
    throw Error("Invalid request");
  const seq = BigInt(message.sequence);
  if (seq > 0xffffffffffffffffn) throw Error("Sequence overflow");
  const t = type(requests[message.id]);
  const data = message.data ?? {};
  if (typeof data !== "object" || Array.isArray(data))
    throw Error("Invalid body");
  if (message.id === 2001 && ![0, 1, 2].includes(data.mode))
    throw Error("Invalid mode");
  if (message.id === 4003 && ![1, 2, 3].includes(data.skillId))
    throw Error("Invalid skill");
  // Never let protobuf coerce a rounded JS Number into a 64-bit identity.
  for (const field of t.fieldsArray)
    if (field.type === "uint64" && data[field.name] !== undefined) {
      const value = data[field.name];
      if (
        typeof value !== "string" ||
        !/^[0-9]{1,20}$/.test(value) ||
        BigInt(value) > 0xffffffffffffffffn
      )
        throw Error("uint64 must be a decimal string");
    }
  if (
    message.id === 1001 &&
    (typeof data.username !== "string" ||
      !data.username.length ||
      data.username.length > 64 ||
      typeof data.password !== "string" ||
      !data.password.length ||
      data.password.length > 128)
  )
    throw Error("Invalid credentials");
  for (const field of t.fieldsArray)
    if (
      field.type === "float" &&
      data[field.name] !== undefined &&
      !Number.isFinite(data[field.name])
    )
      throw Error("Invalid coordinate");
  const obj = t.fromObject(data),
    error = t.verify(obj);
  if (error) throw Error(error);
  return frame(message.id, seq, t.encode(obj).finish());
}
export function frame(id, seq, payload) {
  if (payload.length + HEADER > MAX_FRAME) throw Error("Frame too large");
  const out = Buffer.alloc(HEADER + payload.length);
  out.writeUInt32BE(out.length);
  out.writeUInt32BE(id, 4);
  out.writeBigUInt64BE(BigInt(seq), 10);
  out.set(payload, HEADER);
  return out;
}
export function decodeResponse(bytes) {
  const id = bytes.readUInt32BE(4),
    name = responses[id];
  if (!name) throw Error("Unknown response");
  const t = type(name);
  return {
    id,
    sequence: bytes.readBigUInt64BE(10).toString(),
    data: t.toObject(t.decode(bytes.subarray(HEADER)), {
      longs: String,
      defaults: true,
      arrays: true,
    }),
  };
}
export class FrameReader {
  buffer = Buffer.alloc(0);
  push(chunk, receive) {
    // TCP chunks can contain multiple full frames; retain at most one incomplete frame.
    while (chunk.length) {
      const target = this.buffer.length < 4 ? 4 : this.buffer.readUInt32BE(0);
      if (
        target < 4 ||
        target > MAX_FRAME ||
        (this.buffer.length >= 4 && target < HEADER)
      )
        throw Error("Invalid frame length");
      const take = Math.min(target - this.buffer.length, chunk.length);
      this.buffer = Buffer.concat([this.buffer, chunk.subarray(0, take)]);
      chunk = chunk.subarray(take);
      if (this.buffer.length >= 4) {
        const size = this.buffer.readUInt32BE(0);
        if (size < HEADER || size > MAX_FRAME)
          throw Error("Invalid frame length");
        if (this.buffer.length === size) {
          const complete = this.buffer;
          this.buffer = Buffer.alloc(0);
          receive(complete);
        }
      }
    }
  }
}
