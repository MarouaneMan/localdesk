// H.264 decoding with WebCodecs. Payloads stay Annex B (start codes, SPS/PPS
// in band), which VideoDecoder accepts when no `description` is given.

import type { Frame } from "./connection";

/** More queued chunks than this means decoding can't keep up: start over from a keyframe. */
const MAX_QUEUE = 6;

export interface DecoderHandlers {
  /** A decoded frame. The receiver must close() it. `arrivalMs` is when its data arrived. */
  output(frame: VideoFrame, arrivalMs: number | undefined): void;
  /** The decoder lost its state; the next frame it can use is a keyframe. */
  broken(reason: string): void;
  log(message: string): void;
}

export class Decoder {
  private dec: VideoDecoder | null = null;
  private codec: string | null = null;
  /** timestamp (µs) → arrival time, to measure arrival → display. */
  private arrivals = new Map<number, number>();
  private warnedNoSps = false;

  constructor(private readonly h: DecoderHandlers) {}

  /** Frames must come in order and start with a keyframe (the jitter buffer does that). */
  decode(frame: Frame): void {
    const { header, payload } = frame;
    if (header.keyframe) {
      const codec = codecFromSps(payload);
      if (!codec) {
        // e.g. the server runs --source fake
        if (!this.warnedNoSps) this.h.log("keyframe has no SPS: not H.264?");
        this.warnedNoSps = true;
        return;
      }
      if (!this.dec || this.dec.state === "closed") this.dec = this.create();
      if (this.dec.decodeQueueSize > MAX_QUEUE) this.reset();
      if (codec !== this.codec || this.dec.state !== "configured") this.configure(codec);
    } else if (!this.dec || this.dec.state !== "configured") {
      return; // waiting for a keyframe; the jitter buffer already knows
    } else if (this.dec.decodeQueueSize > MAX_QUEUE) {
      this.reset();
      this.h.broken(`decoder fell behind (${MAX_QUEUE}+ frames queued)`);
      return;
    }
    if (!this.dec || this.dec.state !== "configured") return;

    this.arrivals.set(header.timestampUs, frame.arrivalMs);
    if (this.arrivals.size > 200) this.arrivals.delete(this.arrivals.keys().next().value!);
    try {
      this.dec.decode(
        new EncodedVideoChunk({ type: header.keyframe ? "key" : "delta", timestamp: header.timestampUs, data: payload }),
      );
    } catch (e) {
      this.fail(this.dec, `decode: ${e instanceof Error ? e.message : e}`);
    }
  }

  /** Chunks waiting in the decoder. */
  get queued(): number {
    return this.dec && this.dec.state === "configured" ? this.dec.decodeQueueSize : 0;
  }

  close(): void {
    if (this.dec && this.dec.state !== "closed") this.dec.close();
    this.dec = null;
    this.codec = null;
  }

  private create(): VideoDecoder {
    const dec: VideoDecoder = new VideoDecoder({
      output: (vf) => {
        const arrival = this.arrivals.get(vf.timestamp);
        this.arrivals.delete(vf.timestamp);
        this.h.output(vf, arrival);
      },
      error: (e) => this.fail(dec, `decoder error: ${e.message}`),
    });
    return dec;
  }

  private configure(codec: string): void {
    const config: VideoDecoderConfig = { codec, optimizeForLatency: true };
    try {
      this.dec!.configure(config);
      if (codec !== this.codec) this.h.log(`decoder configured: ${codec}`);
      this.codec = codec;
    } catch (e) {
      this.h.log(`configure ${codec}: ${e instanceof Error ? e.message : e}`);
      return;
    }
    VideoDecoder.isConfigSupported(config).then(
      (r) => r.supported || this.h.log(`this browser can't decode ${codec}`),
      () => {},
    );
  }

  private reset(): void {
    this.dec?.reset(); // back to "unconfigured", queue dropped
    this.codec = null;
    this.arrivals.clear();
  }

  private fail(dec: VideoDecoder, reason: string): void {
    if (dec !== this.dec) return; // an old decoder we already replaced
    this.close();
    this.h.broken(reason);
  }
}

/**
 * `avc1.PPCCLL` from the first SPS in an Annex B access unit:
 * profile_idc, constraint flags and level_idc are the 3 bytes after the NAL header.
 */
export function codecFromSps(b: Uint8Array): string | null {
  for (let i = 0; i + 6 < b.length; i++) {
    if (b[i] === 0 && b[i + 1] === 0 && b[i + 2] === 1) {
      if ((b[i + 3] & 0x1f) === 7) {
        const hex = (x: number) => x.toString(16).padStart(2, "0");
        return `avc1.${hex(b[i + 4])}${hex(b[i + 5])}${hex(b[i + 6])}`;
      }
      i += 2;
    }
  }
  return null;
}
