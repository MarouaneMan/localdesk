import { afterEach, beforeEach, describe, expect, it, vi } from "vitest";
import { JitterBuffer } from "./jitter";

interface F {
  header: { seq: number; keyframe: boolean };
}
const f = (seq: number, keyframe = false): F => ({ header: { seq, keyframe } });
const key = (seq: number) => f(seq, true);

function setup(opts = {}) {
  const released: number[] = [];
  const waits: number[] = [];
  let requests = 0;
  const jb = new JitterBuffer<F>(
    {
      release: (fr, w) => {
        released.push(fr.header.seq);
        waits.push(w);
      },
      requestKeyframe: () => requests++,
    },
    { maxWaitMs: 50, retryMs: 1000, now: () => Date.now(), ...opts },
  );
  const push = (...frames: F[]) => frames.forEach((fr) => jb.push(fr));
  return { jb, push, released, waits, requests: () => requests };
}

beforeEach(() => vi.useFakeTimers());
afterEach(() => vi.useRealTimers());

describe("JitterBuffer", () => {
  it("releases in-order frames right away", () => {
    const { push, released, waits, requests, jb } = setup();
    push(key(0), f(1), f(2), f(3));
    expect(released).toEqual([0, 1, 2, 3]);
    expect(waits).toEqual([0, 0, 0, 0]);
    expect(requests()).toBe(0);
    expect(jb.size).toBe(0);
  });

  it("reorders frames that arrive within the wait window", () => {
    const { push, released, waits, requests, jb } = setup();
    push(key(0), f(2), f(3));
    expect(released).toEqual([0]);
    vi.advanceTimersByTime(40);
    push(f(1));
    expect(released).toEqual([0, 1, 2, 3]);
    expect(waits).toEqual([0, 0, 40, 40]);
    vi.advanceTimersByTime(1000);
    expect(requests()).toBe(0);
    expect(jb.counters).toMatchObject({ late: 0, broken: 0, gaps: 0 });
  });

  it("waits for a keyframe that arrives after the frames behind it (startup)", () => {
    const { push, released, requests } = setup();
    push(f(1), f(2));
    expect(released).toEqual([]);
    push(key(0));
    expect(released).toEqual([0, 1, 2]);
    expect(requests()).toBe(0);
  });

  it("asks for a keyframe when a frame is late past the window, then jumps to it", () => {
    const { push, released, requests, jb } = setup();
    push(key(0), f(1), f(3), f(4));
    vi.advanceTimersByTime(49);
    expect(requests()).toBe(0);
    vi.advanceTimersByTime(1);
    expect(requests()).toBe(1);
    expect(jb.counters.gaps).toBe(1);
    expect(released).toEqual([0, 1]);

    push(key(6)); // the requested keyframe
    expect(released).toEqual([0, 1, 6]);
    expect(jb.counters.broken).toBe(2); // 3 and 4 depended on 2

    push(f(2), f(5)); // stragglers from before the keyframe
    expect(jb.counters.late).toBe(2);
    push(f(7));
    expect(released).toEqual([0, 1, 6, 7]);
    vi.advanceTimersByTime(5000);
    expect(requests()).toBe(1); // no retry once recovered
  });

  it("resumes without drops if the missing frame shows up before the keyframe", () => {
    const { push, released, requests, jb } = setup();
    push(key(0), f(2), f(3));
    vi.advanceTimersByTime(60);
    expect(requests()).toBe(1);
    push(f(1));
    expect(released).toEqual([0, 1, 2, 3]);
    expect(jb.counters.broken).toBe(0);
    push(key(4), f(5)); // the requested keyframe, now just the next frame
    expect(released).toEqual([0, 1, 2, 3, 4, 5]);
  });

  it("doesn't drop the frame just before an early keyframe", () => {
    const { push, released, requests, jb } = setup();
    push(key(0), f(1), key(3)); // 2 is a few ms behind the keyframe
    vi.advanceTimersByTime(20);
    push(f(2));
    expect(released).toEqual([0, 1, 2, 3]);
    expect(jb.counters).toMatchObject({ late: 0, broken: 0, gaps: 0 });
    expect(requests()).toBe(0);
  });

  it("jumps to a held keyframe when the wait runs out, without asking for one", () => {
    const { push, released, requests, jb } = setup();
    push(key(0), f(1), f(3), key(4), f(5));
    expect(released).toEqual([0, 1]);
    vi.advanceTimersByTime(50);
    expect(released).toEqual([0, 1, 4, 5]);
    expect(jb.counters).toMatchObject({ broken: 1, gaps: 1 });
    push(f(2));
    expect(jb.counters.late).toBe(1);
    vi.advanceTimersByTime(1000);
    expect(requests()).toBe(0);
  });

  it("drops duplicates and old frames", () => {
    const { push, released, jb } = setup();
    push(key(0), f(1), f(1), f(0));
    expect(jb.counters.late).toBe(2);
    push(f(3), f(3));
    expect(jb.counters.duplicates).toBe(1);
    push(f(2));
    expect(released).toEqual([0, 1, 2, 3]);
  });

  it("re-asks for a keyframe if it doesn't come", () => {
    const { push, requests } = setup();
    push(key(0), f(2));
    vi.advanceTimersByTime(50);
    expect(requests()).toBe(1);
    vi.advanceTimersByTime(1000);
    expect(requests()).toBe(2);
  });

  it("after markBroken, holds everything until a keyframe", () => {
    const { push, released, requests, jb } = setup();
    push(key(0), f(1));
    jb.markBroken();
    expect(requests()).toBe(1);
    push(f(2), f(3));
    expect(released).toEqual([0, 1]);
    push(key(4), f(5));
    expect(released).toEqual([0, 1, 4, 5]);
    expect(jb.counters.broken).toBe(2);
  });

  it("asks for a keyframe if the stream starts without one", () => {
    const { push, requests, released } = setup();
    push(f(0), f(1));
    expect(requests()).toBe(0);
    vi.advanceTimersByTime(1000);
    push(f(2));
    expect(requests()).toBe(1);
    expect(released).toEqual([]);
  });

  it("caps how many frames it holds", () => {
    const { push, jb } = setup({ maxHeld: 3 });
    push(key(0), f(2), f(3), f(4), f(5));
    expect(jb.size).toBe(3);
    expect(jb.counters.broken).toBe(1);
  });

  it("stops releasing if the decoder breaks during a release", () => {
    const released: number[] = [];
    const jb: JitterBuffer<F> = new JitterBuffer<F>(
      {
        release: (fr) => {
          released.push(fr.header.seq);
          if (fr.header.seq === 1) jb.markBroken();
        },
        requestKeyframe: () => {},
      },
      { now: () => Date.now() },
    );
    jb.push(key(0));
    jb.push(f(2));
    jb.push(f(3));
    jb.push(f(1)); // releases 1, which breaks the decoder: 2 and 3 must stay
    expect(released).toEqual([0, 1]);
    jb.push(key(4));
    expect(released).toEqual([0, 1, 4]);
    expect(jb.counters.broken).toBe(2);
  });
});
