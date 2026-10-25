// Reorder buffer between the network and the decoder.
//
// Frames arrive out of order (each one is its own stream) and H.264 P-frames
// need the frame before them. So frames are released strictly in seq order, as
// soon as the next one is there, with no fixed delay. When one is missing:
//
// - wait up to maxWaitMs for it, holding the frames after it;
// - then, if a later keyframe is already held, jump to it (it needs no earlier
//   frames; everything older is dropped);
// - otherwise ask for a keyframe and keep waiting for whichever comes first:
//   the missing frame (resume, nothing lost) or a keyframe (jump to it).
//
// A keyframe that arrives early waits like any other frame instead of being
// jumped to at once: often the frame just before it is only a few ms behind.
//
// Streams are reliable, so a "missing" frame is only late. Usually it's a big
// keyframe that finishes after the small frames sent just after it.
//
// No DOM here, so it can be unit-tested (see jitter.test.ts).

export interface Orderable {
  header: { seq: number; keyframe: boolean };
}

export interface JitterHandlers<F> {
  /** Next frame in order. `waitMs` = time it spent in the buffer. */
  release(frame: F, waitMs: number): void;
  /** `reason` is for logging. */
  requestKeyframe(reason: string): void;
}

export interface JitterOptions {
  /** How long to wait for a missing frame before asking for a keyframe. */
  maxWaitMs?: number;
  /** Ask again if the keyframe hasn't come after this long. */
  retryMs?: number;
  /** Most frames held while stuck; the oldest go first. */
  maxHeld?: number;
  now?: () => number;
}

export interface JitterCounters {
  /** Arrived after its turn had passed. */
  late: number;
  /** Discarded because they could never be decoded (older than a keyframe we jumped to). */
  broken: number;
  duplicates: number;
  /** Times the wait window ran out. */
  gaps: number;
  keyframeRequests: number;
}

interface Held<F> {
  frame: F;
  at: number;
}

export class JitterBuffer<F extends Orderable> {
  readonly counters: JitterCounters = { late: 0, broken: 0, duplicates: 0, gaps: 0, keyframeRequests: 0 };

  private held = new Map<number, Held<F>>();
  /** Seq of the last frame given to the decoder. */
  private last = -1;
  /** The decoder has no usable state: only a keyframe can restart it. */
  private needKey = true;
  private lastRequest: number;
  private timer: ReturnType<typeof setTimeout> | null = null;
  /** The missing seq the timer is waiting for. */
  private timerSeq = -1;
  /** The missing seq whose wait window ran out (a keyframe was requested). */
  private expired = -1;

  private readonly maxWaitMs: number;
  private readonly retryMs: number;
  private readonly maxHeld: number;
  private readonly now: () => number;

  constructor(
    private readonly handlers: JitterHandlers<F>,
    opts: JitterOptions = {},
  ) {
    this.maxWaitMs = opts.maxWaitMs ?? 50;
    this.retryMs = opts.retryMs ?? 1000;
    this.maxHeld = opts.maxHeld ?? 120;
    this.now = opts.now ?? (() => performance.now());
    // The server starts every session with a keyframe; only ask if it doesn't show up.
    this.lastRequest = this.now();
  }

  /** Frames waiting for an earlier one. */
  get size(): number {
    return this.held.size;
  }

  push(frame: F): void {
    const { seq, keyframe } = frame.header;
    if (seq <= this.last) {
      this.counters.late++;
      return;
    }
    if (this.held.has(seq)) {
      this.counters.duplicates++;
      return;
    }
    this.held.set(seq, { frame, at: this.now() });
    const gaveUp = this.expired === this.last + 1;
    if (keyframe && (this.needKey || (gaveUp && seq > this.last + 1))) this.jumpTo(seq);
    this.drain();
  }

  /** The decoder lost its state (error or reset): wait for a keyframe. */
  markBroken(): void {
    this.needKey = true;
    this.request("decoder reset");
    this.drain();
  }

  close(): void {
    this.clearTimer();
    this.held.clear();
  }

  private jumpTo(seq: number): void {
    for (const s of this.held.keys()) {
      if (s < seq) {
        this.held.delete(s);
        this.counters.broken++;
      }
    }
    this.last = seq - 1;
    this.needKey = false;
  }

  private drain(): void {
    // Re-check needKey each time: release() can lead to markBroken() (decoder error).
    while (!this.needKey) {
      const h = this.held.get(this.last + 1);
      if (!h) break;
      this.held.delete(++this.last);
      this.handlers.release(h.frame, this.now() - h.at);
    }
    if (this.held.size === 0) return this.clearTimer();

    // Stuck: either waiting for a keyframe, or for the frame after `last`.
    while (this.held.size > this.maxHeld) {
      this.held.delete(Math.min(...this.held.keys()));
      this.counters.broken++;
    }
    if (this.needKey) {
      this.clearTimer();
      if (this.now() - this.lastRequest >= this.retryMs) this.request("still no keyframe");
      return;
    }
    const missing = this.last + 1;
    if (this.timer === null || this.timerSeq !== missing) {
      this.clearTimer();
      this.timerSeq = missing;
      this.timer = setTimeout(() => this.onTimeout(missing), this.maxWaitMs);
    }
  }

  /** `missing` still hasn't come: skip to a held keyframe, or ask for one (and keep asking). */
  private onTimeout(missing: number, retry = false): void {
    this.timer = null;
    if (this.needKey || this.last + 1 !== missing || this.held.size === 0) return;
    if (!retry) {
      this.counters.gaps++;
      const keys = [...this.held].filter(([, h]) => h.frame.header.keyframe).map(([s]) => s);
      if (keys.length) {
        this.jumpTo(Math.min(...keys));
        return this.drain();
      }
    }
    this.expired = missing;
    this.request(`frame ${missing} ${retry ? "still " : ""}missing after ${retry ? this.retryMs : this.maxWaitMs} ms`);
    this.timerSeq = missing;
    this.timer = setTimeout(() => this.onTimeout(missing, true), this.retryMs);
  }

  private request(reason: string): void {
    this.lastRequest = this.now();
    this.counters.keyframeRequests++;
    this.handlers.requestKeyframe(reason);
  }

  private clearTimer(): void {
    if (this.timer !== null) clearTimeout(this.timer);
    this.timer = null;
  }
}
