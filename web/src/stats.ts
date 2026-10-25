import type { Frame } from "./connection";

export interface Snapshot {
  lastSeq: number;
  received: number;
  fps: number;
  mbps: number;
  keyframes: number;
  /** How much later than the best frame seen so far, in ms (avg/max over the last second). */
  delayAvgMs: number;
  delayMaxMs: number;
  /** RFC 3550-style smoothed inter-arrival jitter, ms. */
  jitterMs: number;
  outOfOrder: number;
  /** Seqs skipped over that haven't arrived (yet). */
  missing: number;
  corrupt: number;
}

/**
 * Collects per-frame timing. Needs no clock sync: one-way delay is
 * (arrival − server timestamp), which includes an unknown clock offset,
 * so we report it relative to the smallest value seen. The offset cancels out.
 */
export class Stats {
  private received = 0;
  private outOfOrder = 0;
  private corrupt = 0;
  private maxSeq = -1;
  private missingSeqs = new Set<number>();
  private minDelay = Infinity;
  private jitter = 0;
  private prev: { arrivalMs: number; tsMs: number } | null = null;

  // Reset every snapshot.
  private windowFrames = 0;
  private windowBytes = 0;
  private windowKeyframes = 0;
  private windowDelaySum = 0;
  private windowDelayMax = 0;
  private windowStart = performance.now();

  add({ header, payload, arrivalMs }: Frame): void {
    this.received++;
    this.windowFrames++;
    this.windowBytes += payload.length;
    if (header.keyframe) this.windowKeyframes++;
    if (!payloadOk(header.seq, header.payloadLen, payload)) this.corrupt++;

    // Ordering and gaps.
    if (header.seq > this.maxSeq) {
      if (this.maxSeq >= 0) for (let s = this.maxSeq + 1; s < header.seq; s++) this.missingSeqs.add(s);
      this.maxSeq = header.seq;
    } else {
      this.outOfOrder++;
      this.missingSeqs.delete(header.seq);
    }

    // Relative one-way delay.
    const tsMs = header.timestampUs / 1000;
    const delay = arrivalMs - tsMs;
    this.minDelay = Math.min(this.minDelay, delay);
    const rel = delay - this.minDelay;
    this.windowDelaySum += rel;
    this.windowDelayMax = Math.max(this.windowDelayMax, rel);

    // Jitter: how much arrival spacing differs from send spacing.
    if (this.prev) {
      const d = arrivalMs - this.prev.arrivalMs - (tsMs - this.prev.tsMs);
      this.jitter += (Math.abs(d) - this.jitter) / 16;
    }
    this.prev = { arrivalMs, tsMs };
  }

  snapshot(): Snapshot {
    const now = performance.now();
    const secs = (now - this.windowStart) / 1000;
    const s: Snapshot = {
      lastSeq: this.maxSeq,
      received: this.received,
      fps: this.windowFrames / secs,
      mbps: (this.windowBytes * 8) / 1e6 / secs,
      keyframes: this.windowKeyframes,
      delayAvgMs: this.windowFrames ? this.windowDelaySum / this.windowFrames : 0,
      delayMaxMs: this.windowDelayMax,
      jitterMs: this.jitter,
      outOfOrder: this.outOfOrder,
      missing: this.missingSeqs.size,
      corrupt: this.corrupt,
    };
    this.windowFrames = this.windowBytes = this.windowKeyframes = 0;
    this.windowDelaySum = this.windowDelayMax = 0;
    this.windowStart = now;
    return s;
  }
}

/** The fake source fills byte i of frame seq with (seq + i) & 0xff; check both ends. */
function payloadOk(seq: number, len: number, p: Uint8Array): boolean {
  if (p.length !== len) return false;
  if (len === 0) return true;
  return p[0] === (seq & 0xff) && p[len - 1] === ((seq + len - 1) & 0xff);
}
