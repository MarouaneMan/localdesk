import { chooseTransport, connect, errorText, type Conn, type Frame } from "./connection";
import { Decoder } from "./decoder";
import { encodeClick, encodeMove, encodeRequestKeyframe, encodeSuspend } from "./protocol";
import { JitterBuffer, type JitterCounters } from "./jitter";
import { Renderer } from "./renderer";
import { Stats, type Snapshot } from "./stats";
import { Trackpad } from "./trackpad";

/** The stream port from the page's localdesk-port meta tag (see index.html), else 4433. */
function streamPort(): number {
  const v = Number(document.querySelector<HTMLMetaElement>('meta[name="localdesk-port"]')?.content);
  return Number.isInteger(v) && v > 0 && v < 65536 ? v : 4433;
}

const SERVER_PORT = streamPort(); // UDP for WebTransport, TCP for WebSocket
const TRANSPORT = chooseTransport();

const $ = (id: string) => document.getElementById(id)!;
const status = $("status");
const table = $("stats");
const logEl = $("log");
const panel = $("panel");
const renderer = new Renderer($("video") as HTMLCanvasElement);

// Stats panel toggle, remembered per browser; hidden by default.
const PANEL_KEY = "localdesk.panelHidden";
try {
  panel.classList.toggle("hidden", localStorage.getItem(PANEL_KEY) !== "0");
} catch {
  // storage blocked: keep the default
}
$("toggle").addEventListener("click", () => {
  const hidden = panel.classList.toggle("hidden");
  try {
    localStorage.setItem(PANEL_KEY, hidden ? "1" : "0");
  } catch {
    // ignore
  }
});

// iPhone has no console without Web Inspector, so errors go on the page.
function log(msg: string): void {
  const line = `${new Date().toLocaleTimeString()} ${msg}\n`;
  logEl.textContent = (line + (logEl.textContent ?? "")).slice(0, 5000);
}
// Brave on iOS injects a wallet script whose errors aren't ours.
const isForeign = (msg: string) => msg.includes("ethereum");
window.addEventListener("error", (e) => {
  // No filename = "Script error." from a cross-origin/injected script; ours always have one.
  if (!e.filename || isForeign(String(e.message))) return e.preventDefault();
  log(`JS error: ${e.message} (${e.filename}:${e.lineno})`);
});
window.addEventListener("unhandledrejection", (e) => {
  const msg = errorText(e.reason);
  if (isForeign(msg)) return e.preventDefault();
  log(`unhandled: ${msg}`);
});

// Keep the screen on: a locked iPhone suspends the page, which stops reading frames.
// First the Screen Wake Lock API; if the browser refuses it (iOS Safari does here), a tiny
// muted looping video, since iOS doesn't auto-lock while a video plays. Both stop when the
// page is hidden, so they start again when it's visible, and on a tap (in case play() needs
// one).
const awakeVideo = $("awake") as HTMLVideoElement;
let wakeLocked = false;
let wakeLockRefused = false;

async function keepAwake(fromTap = false): Promise<void> {
  if (document.visibilityState !== "visible") return;
  if (!wakeLockRefused && "wakeLock" in navigator) {
    if (wakeLocked) return;
    try {
      const lock = await navigator.wakeLock.request("screen");
      wakeLocked = true;
      lock.addEventListener("release", () => {
        wakeLocked = false;
      });
      log("wake lock on");
      return;
    } catch (e) {
      wakeLockRefused = true;
      log(`wake lock refused (${errorText(e)}): using a looping video`);
    }
  }
  if (!awakeVideo.paused) return;
  try {
    await awakeVideo.play();
    log("keep-awake video playing");
  } catch (e) {
    if (fromTap) log(`keep-awake video: ${errorText(e)}`);
  }
}
awakeVideo.addEventListener("pause", () => {
  if (document.visibilityState === "visible") log("keep-awake video paused (tap to restart)");
});
document.addEventListener("visibilitychange", () => void keepAwake());
document.addEventListener("click", () => void keepAwake(true));
void keepAwake();

const ms = (avg: number, max: number) => `avg ${avg.toFixed(1)} · max ${max.toFixed(1)} ms`;

function render(s: Snapshot, j: JitterCounters, rttMs: number | null): void {
  const rows: [string, string][] = [
    ["decoded fps", s.decodedFps.toFixed(1)],
    ["received fps", s.fps.toFixed(1)],
    ["bitrate", `${s.mbps.toFixed(1)} Mbit/s`],
    ["arrival → shown", ms(s.latencyAvgMs, s.latencyMaxMs)],
    ["buffer wait", ms(s.waitAvgMs, s.waitMaxMs)],
    ["delay above best", ms(s.delayAvgMs, s.delayMaxMs)],
    ["jitter", `${s.jitterMs.toFixed(2)} ms`],
    ["rtt", rttMs === null ? "n/a" : `${rttMs.toFixed(1)} ms`],
    ["dropped", `late ${j.late} · broken ${j.broken}`],
    ["keyframe requests", String(j.keyframeRequests)],
    ["gaps", String(j.gaps)],
    ["out of order", String(s.outOfOrder)],
    ["received", `${s.received} (last seq ${s.lastSeq})`],
    ["keyframes/s", String(s.keyframes)],
  ];
  if (s.badLength) rows.push(["bad length", String(s.badLength)]);
  if (j.duplicates) rows.push(["duplicates", String(j.duplicates)]);
  table.replaceChildren(
    ...rows.map(([k, v]) => {
      const tr = document.createElement("tr");
      tr.innerHTML = `<th>${k}</th><td>${v}</td>`;
      return tr;
    }),
  );
}

$("suspend").addEventListener("click", () => {
  if (!current) return log("suspend: not connected");
  if (!confirm("Suspend the PC?")) return;
  current.send(encodeSuspend());
  log("suspend requested");
});

// Trackpad-style pointer, taps/long presses as clicks, pinch zoom (see trackpad.ts).
let current: Conn | null = null;

// Layout check after rotations: the video should fill the window, the page unzoomed.
function logLayout(): void {
  const v = window.visualViewport;
  const r = $("video").getBoundingClientRect();
  log(
    `layout: window ${innerWidth}x${innerHeight}, video ${Math.round(r.left)},${Math.round(r.top)} ` +
      `${Math.round(r.width)}x${Math.round(r.height)}` +
      (v ? `, viewport scale ${v.scale.toFixed(2)} offset ${Math.round(v.offsetLeft)},${Math.round(v.offsetTop)}` : ""),
  );
}
window.addEventListener("resize", () => setTimeout(logLayout, 300));
const trackpad = new Trackpad($("video") as HTMLCanvasElement, {
  move: (x, y) => current?.send(encodeMove(x, y)),
  click: (button, x, y) => current?.send(encodeClick(button, x, y)),
});

async function session(): Promise<void> {
  status.textContent = `connecting (${TRANSPORT}) to ${location.hostname}:${SERVER_PORT}`;
  const conn = connect(TRANSPORT, location.hostname, SERVER_PORT, log);
  current = conn;
  const stats = new Stats();

  // network → jitter buffer (reorders) → decoder → canvas
  const decoder = new Decoder({
    output: (vf, arrivalMs) => {
      const resized = renderer.draw(vf);
      if (resized) trackpad.apply();
      if (arrivalMs !== undefined) stats.displayed(performance.now() - arrivalMs);
    },
    broken: (reason) => {
      log(reason);
      jitter.markBroken();
    },
    log,
  });
  const jitter: JitterBuffer<Frame> = new JitterBuffer<Frame>({
    release: (frame, waitMs) => {
      stats.released(waitMs);
      decoder.decode(frame);
    },
    requestKeyframe: (reason) => {
      log(`keyframe request: ${reason}`);
      conn.send(encodeRequestKeyframe());
    },
  });

  const timer = setInterval(async () => render(stats.snapshot(), jitter.counters, await conn.rttMs()), 1000);
  try {
    conn.ready.then(
      () => {
        status.textContent = `connected (${conn.kind})`;
        log(`connected (${conn.kind})`);
      },
      () => {}, // the failure is reported by receive() below
    );
    await conn.receive({
      onFrame: (f) => {
        stats.add(f);
        jitter.push(f);
      },
      onError: log,
    });
    log("session closed");
  } finally {
    clearInterval(timer);
    if (current === conn) current = null;
    jitter.close();
    decoder.close();
    conn.close();
  }
}

// Reconnect forever, so restarting the server doesn't need a page reload.
(async () => {
  if (TRANSPORT === "WebTransport" && typeof WebTransport === "undefined") {
    status.textContent = "this browser has no WebTransport (try ?transport=ws)";
    return;
  }
  if (typeof VideoDecoder === "undefined") {
    status.textContent = "this browser has no WebCodecs VideoDecoder";
    return;
  }
  for (;;) {
    try {
      await session();
    } catch (e) {
      log(`error: ${errorText(e)}`);
    }
    status.textContent = "disconnected, retrying…";
    await new Promise((r) => setTimeout(r, 1000));
  }
})();
