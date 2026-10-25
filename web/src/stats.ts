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
  /** Payload length didn't match the header. */
  badLength: number;
  /** Frames drawn per second. */
  decodedFps: number;
  /** Time frames spent in the jitter buffer (avg/max over the last second). */
  waitAvgMs: number;
  waitMaxMs: number;
  /** Last byte arrived → frame drawn (avg/max over the last second). */
  latencyAvgMs: number;
  latencyMaxMs: number;
}

/** Average and max of the values added since the last take(). */
class Window {
  private n = 0;
  private sum = 0;
  private max = 0;
  add(v: number): void {
    this.n++;
    this.sum += v;
    this.max = Math.max(this.max, v);
  }
  take(): { n: number; avg: number; max: number } {
    const r = { n: this.n, avg: this.n ? this.sum / this.n : 0, max: this.max };
    this.n = this.sum = this.max = 0;
    return r;
  }
}

/**
 * Collects per-frame timing. Needs no clock sync: one-way delay is
 * (arrival − server timestamp), which includes an unknown clock offset,
 * so we report it relative to the smallest value seen. The offset cancels out.
 */
export class Stats {
  private received = 0;
  private outOfOrder = 0;
  private badLength = 0;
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
  private wait = new Window();
  private latency = new Window();

  /** A frame left the jitter buffer after `ms`. */
  released(ms: number): void {
    this.wait.add(ms);
  }

  /** A frame was drawn `ms` after its data arrived. */
  displayed(ms: number): void {
    this.latency.add(ms);
  }

  add({ header, payload, arrivalMs }: Frame): void {
    this.received++;
    this.windowFrames++;
    this.windowBytes += payload.length;
    if (header.keyframe) this.windowKeyframes++;
    if (payload.length !== header.payloadLen) this.badLength++;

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
    const wait = this.wait.take();
    const latency = this.latency.take();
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
      badLength: this.badLength,
      decodedFps: latency.n / secs,
      waitAvgMs: wait.avg,
      waitMaxMs: wait.max,
      latencyAvgMs: latency.avg,
      latencyMaxMs: latency.max,
    };
    this.windowFrames = this.windowBytes = this.windowKeyframes = 0;
    this.windowDelaySum = this.windowDelayMax = 0;
    this.windowStart = now;
    return s;
  }
}
