// Mirror of src/proto/proto.h. Keep the two in sync.
//
// offset size field
//      0    1 version      (= VERSION)
//      1    1 flags        (bit 0 = keyframe)
//      2    2 reserved
//      4    4 seq
//      8    8 timestamp_us (server monotonic clock; only differences matter)
//     16    4 payload_len
// Big-endian.

export const VERSION = 1;
export const HEADER_LEN = 20;

export interface FrameHeader {
  keyframe: boolean;
  seq: number;
  timestampUs: number;
  payloadLen: number;
}

export function decodeHeader(b: Uint8Array): FrameHeader {
  if (b.length < HEADER_LEN) throw new Error(`header too short: ${b.length} < ${HEADER_LEN}`);
  if (b[0] !== VERSION) throw new Error(`unsupported version ${b[0]}, expected ${VERSION}`);
  const v = new DataView(b.buffer, b.byteOffset, HEADER_LEN);
  return {
    keyframe: (b[1] & 1) !== 0,
    seq: v.getUint32(4),
    // u64 µs fits a JS number exactly for ~285 years of uptime.
    timestampUs: Number(v.getBigUint64(8)),
    payloadLen: v.getUint32(16),
  };
}

// Control stream (client → server), one bidirectional stream opened by the client.
// Each message starts with a type byte.
export const CONTROL_REQUEST_KEYFRAME = 0x01;

export const CONTROL_CLICK = 0x02;
export const CONTROL_MOVE = 0x03;
export const CONTROL_SUSPEND = 0x04;
export const CONTROL_LOG = 0x05;

/** A line of the page's log, printed by the server (max 1000 bytes of UTF-8). */
export function encodeLog(text: string): Uint8Array<ArrayBuffer> {
  let utf8 = new TextEncoder().encode(text);
  if (utf8.length > 1000) utf8 = utf8.slice(0, 1000);
  const b = new Uint8Array(3 + utf8.length);
  new DataView(b.buffer).setUint16(1, utf8.length);
  b[0] = CONTROL_LOG;
  b.set(utf8, 3);
  return b;
}

export function encodeSuspend(): Uint8Array<ArrayBuffer> {
  return new Uint8Array([CONTROL_SUSPEND]);
}

export function encodeRequestKeyframe(): Uint8Array<ArrayBuffer> {
  return new Uint8Array([CONTROL_REQUEST_KEYFRAME]);
}

export type Button = "left" | "right";

/** A click at (x, y) of the picture, each from 0 (left/top) to 1 (right/bottom). */
export function encodeClick(button: Button, x: number, y: number): Uint8Array<ArrayBuffer> {
  const b = new Uint8Array(6);
  const v = new DataView(b.buffer);
  b[0] = CONTROL_CLICK;
  b[1] = button === "left" ? 0 : 1;
  v.setUint16(2, q(x));
  v.setUint16(4, q(y));
  return b;
}

const q = (f: number) => Math.round(Math.min(1, Math.max(0, f)) * 65535);

/** Move the pointer to (x, y) of the picture, each from 0 to 1. */
export function encodeMove(x: number, y: number): Uint8Array<ArrayBuffer> {
  const b = new Uint8Array(5);
  const v = new DataView(b.buffer);
  b[0] = CONTROL_MOVE;
  v.setUint16(1, q(x));
  v.setUint16(3, q(y));
  return b;
}
