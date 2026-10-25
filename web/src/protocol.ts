// Mirror of crates/proto/src/lib.rs. Keep the two in sync.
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

export function encodeRequestKeyframe(): Uint8Array {
  return new Uint8Array([CONTROL_REQUEST_KEYFRAME]);
}
