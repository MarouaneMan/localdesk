// Touch input on the video, like a laptop trackpad, plus pinch zoom.
//
// - One finger drag moves the desktop pointer by the finger's movement, with acceleration
//   (slow = the pointer moves as far as the finger on the visible picture, fast swipe =
//   further). The page keeps the pointer position itself and sends it as an absolute
//   position; it starts at the center, so the first move puts the pointer there.
// - Tap: left click at the pointer. Long press without moving: right click at the pointer.
// - Two fingers: pinch to zoom the picture on the phone only (the desktop doesn't change),
//   drag to pan. While zoomed, the view follows the pointer.
//
// The canvas is letterboxed (object-fit: contain); zoom is a CSS transform on it.

import type { Button } from "./protocol";

export interface TrackpadHandlers {
  /** Pointer position in the picture, 0..1 each. */
  move(x: number, y: number): void;
  click(button: Button, x: number, y: number): void;
}

const LONG_PRESS_MS = 500;
/** Finger travel that turns a tap into a move. */
const TAP_SLOP_PX = 8;
const MAX_ZOOM = 6;
/** Acceleration: no gain below this finger speed (px/ms), then GAIN_PER_SPEED more per px/ms. */
const ACCEL_FROM = 0.3;
const GAIN_PER_SPEED = 2.5;
const MAX_GAIN = 4;
/** While zoomed, the view scrolls when the pointer gets this close to its edge (share of the view). */
const FOLLOW_MARGIN = 0.1;

interface Point {
  x: number;
  y: number;
}

export class Trackpad {
  /** Pointer, in picture units. */
  private pointer: Point = { x: 0.5, y: 0.5 };
  private zoom = 1;
  /** Picture point at the center of the view. */
  private center: Point = { x: 0.5, y: 0.5 };

  private touches = new Map<number, Point>();
  /** "wait": a gesture ended oddly (e.g. 2 fingers → 1); ignore until every finger is up. */
  private mode: "idle" | "one" | "two" | "wait" = "idle";
  // one finger
  private start: Point = { x: 0, y: 0 };
  private last = { x: 0, y: 0, t: 0 };
  private moved = false;
  private longTimer: ReturnType<typeof setTimeout> | null = null;
  // two fingers
  private pinch: { dist: number; zoom: number; anchor: Point } | null = null;

  constructor(
    private readonly el: HTMLCanvasElement,
    private readonly h: TrackpadHandlers,
  ) {
    el.style.transformOrigin = "0 0";
    el.addEventListener("pointerdown", (e) => this.down(e));
    el.addEventListener("pointermove", (e) => this.moveEvent(e));
    el.addEventListener("pointerup", (e) => this.up(e, false));
    el.addEventListener("pointercancel", (e) => this.up(e, true));
    el.addEventListener("contextmenu", (e) => e.preventDefault());
    window.addEventListener("resize", () => this.apply());
  }

  /** Call when the canvas size (the picture's aspect) changes. */
  apply(): void {
    const b = this.box();
    const half = 1 / (2 * this.zoom);
    this.center.x = clamp(this.center.x, half, 1 - half);
    this.center.y = clamp(this.center.y, half, 1 - half);
    // Picture point `center` lands on the middle of the unzoomed picture box.
    const tx = b.left + b.w / 2 - this.zoom * (b.left + this.center.x * b.w);
    const ty = b.top + b.h / 2 - this.zoom * (b.top + this.center.y * b.h);
    this.el.style.transform = this.zoom === 1 ? "" : `translate(${tx}px, ${ty}px) scale(${this.zoom})`;
  }

  /** The picture inside the (untransformed) canvas element, in element pixels. */
  private box(): { left: number; top: number; w: number; h: number } {
    const W = this.el.clientWidth;
    const H = this.el.clientHeight;
    const aspect = this.el.width / this.el.height;
    const w = Math.min(W, H * aspect);
    const h = w / aspect;
    return { left: (W - w) / 2, top: (H - h) / 2, w, h };
  }

  /** Element pixels (no transform) of a pointer event. */
  private local(e: PointerEvent): Point {
    return { x: e.clientX - this.el.offsetLeft, y: e.clientY - this.el.offsetTop };
  }

  /** Picture point shown at element pixel `p` with the current zoom. */
  private pictureAt(p: Point): Point {
    const b = this.box();
    return {
      x: this.center.x + (p.x - b.left - b.w / 2) / (b.w * this.zoom),
      y: this.center.y + (p.y - b.top - b.h / 2) / (b.h * this.zoom),
    };
  }

  private down(e: PointerEvent): void {
    this.el.setPointerCapture(e.pointerId);
    const p = this.local(e);
    this.touches.set(e.pointerId, p);
    if (this.mode === "idle" && this.touches.size === 1) {
      this.mode = "one";
      this.start = p;
      this.last = { ...p, t: e.timeStamp };
      this.moved = false;
      this.longTimer = setTimeout(() => {
        this.longTimer = null;
        this.mode = "wait"; // no left click when the finger lifts
        this.h.click("right", this.pointer.x, this.pointer.y);
      }, LONG_PRESS_MS);
    } else if (this.touches.size === 2 && (this.mode === "one" || this.mode === "idle")) {
      this.cancelLongPress();
      this.mode = "two";
      this.startPinch();
    }
  }

  private moveEvent(e: PointerEvent): void {
    const prev = this.touches.get(e.pointerId);
    if (!prev) return;
    const p = this.local(e);
    this.touches.set(e.pointerId, p);
    if (this.mode === "one") this.oneFinger(p, e.timeStamp);
    else if (this.mode === "two") this.twoFingers();
  }

  private up(e: PointerEvent, cancelled: boolean): void {
    if (!this.touches.delete(e.pointerId)) return;
    if (this.mode === "one") {
      const tap = !cancelled && !this.moved && this.longTimer !== null;
      this.cancelLongPress();
      if (tap) this.h.click("left", this.pointer.x, this.pointer.y);
    }
    if (this.touches.size === 0) this.mode = "idle";
    else if (this.mode !== "two" || this.touches.size < 2) this.mode = "wait";
    else this.startPinch(); // a third finger lifted: restart from the two left
  }

  private oneFinger(p: Point, t: number): void {
    if (!this.moved) {
      if (Math.hypot(p.x - this.start.x, p.y - this.start.y) <= TAP_SLOP_PX) return;
      this.moved = true;
      this.cancelLongPress();
      this.last = { ...p, t }; // the slop itself doesn't move the pointer
      return;
    }
    const dx = p.x - this.last.x;
    const dy = p.y - this.last.y;
    const dt = Math.max(1, t - this.last.t);
    this.last = { ...p, t };
    const speed = Math.hypot(dx, dy) / dt;
    const gain = Math.min(MAX_GAIN, 1 + Math.max(0, speed - ACCEL_FROM) * GAIN_PER_SPEED);
    const b = this.box();
    this.pointer.x = clamp(this.pointer.x + (dx * gain) / (b.w * this.zoom), 0, 1);
    this.pointer.y = clamp(this.pointer.y + (dy * gain) / (b.h * this.zoom), 0, 1);
    this.h.move(this.pointer.x, this.pointer.y);
    this.follow();
  }

  /** While zoomed, scroll the view so the pointer stays inside it. */
  private follow(): void {
    if (this.zoom === 1) return;
    const half = 1 / (2 * this.zoom);
    const margin = FOLLOW_MARGIN * 2 * half;
    for (const k of ["x", "y"] as const) {
      const lo = this.center[k] - half + margin;
      const hi = this.center[k] + half - margin;
      if (this.pointer[k] < lo) this.center[k] -= lo - this.pointer[k];
      else if (this.pointer[k] > hi) this.center[k] += this.pointer[k] - hi;
    }
    this.apply();
  }

  private fingerPair(): [Point, Point] {
    const [a, b] = [...this.touches.values()];
    return [a, b];
  }

  private startPinch(): void {
    const [a, b] = this.fingerPair();
    const mid = { x: (a.x + b.x) / 2, y: (a.y + b.y) / 2 };
    this.pinch = { dist: Math.max(1, Math.hypot(a.x - b.x, a.y - b.y)), zoom: this.zoom, anchor: this.pictureAt(mid) };
  }

  /** Zoom by the change in finger distance; keep the picture point under the fingers under them. */
  private twoFingers(): void {
    if (!this.pinch) return;
    const [a, b] = this.fingerPair();
    const mid = { x: (a.x + b.x) / 2, y: (a.y + b.y) / 2 };
    this.zoom = clamp((this.pinch.zoom * Math.hypot(a.x - b.x, a.y - b.y)) / this.pinch.dist, 1, MAX_ZOOM);
    const box = this.box();
    this.center.x = this.pinch.anchor.x - (mid.x - box.left - box.w / 2) / (box.w * this.zoom);
    this.center.y = this.pinch.anchor.y - (mid.y - box.top - box.h / 2) / (box.h * this.zoom);
    this.apply();
  }

  private cancelLongPress(): void {
    if (this.longTimer !== null) clearTimeout(this.longTimer);
    this.longTimer = null;
  }
}

function clamp(v: number, lo: number, hi: number): number {
  return Math.min(hi, Math.max(lo, v));
}
