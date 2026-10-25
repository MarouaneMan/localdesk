import { errorText, openControl, receive, type Frame } from "./connection";
import { Decoder } from "./decoder";
import { JitterBuffer, type JitterCounters } from "./jitter";
import { Renderer } from "./renderer";
import { Stats, type Snapshot } from "./stats";

const SERVER_URL = `https://${location.hostname}:4433/`;

const $ = (id: string) => document.getElementById(id)!;
const status = $("status");
const table = $("stats");
const logEl = $("log");
const panel = $("panel");
const renderer = new Renderer($("video") as HTMLCanvasElement);

// Stats panel toggle, remembered per browser.
const PANEL_KEY = "screenshare.panelHidden";
try {
  panel.classList.toggle("hidden", localStorage.getItem(PANEL_KEY) === "1");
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

/**
 * Smoothed RTT from the browser, where supported. Chrome has no WebTransport
 * getStats yet; Safari has it but reports 0, so 0 is treated as unknown.
 */
async function rtt(wt: WebTransport): Promise<number | null> {
  try {
    const stats = await (wt as unknown as { getStats?: () => Promise<{ smoothedRtt?: number }> }).getStats?.();
    return stats?.smoothedRtt || null;
  } catch {
    return null;
  }
}

async function session(): Promise<void> {
  status.textContent = `connecting to ${SERVER_URL}`;
  const wt = new WebTransport(SERVER_URL);
  const stats = new Stats();
  const control = openControl(wt, log);

  // network → jitter buffer (reorders) → decoder → canvas
  const decoder = new Decoder({
    output: (vf, arrivalMs) => {
      renderer.draw(vf);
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
      control.requestKeyframe();
    },
  });

  const timer = setInterval(async () => render(stats.snapshot(), jitter.counters, await rtt(wt)), 1000);
  try {
    wt.ready.then(
      () => {
        status.textContent = "connected";
        log("connected");
      },
      () => {}, // the failure is reported by receive() below
    );
    await receive(wt, {
      onFrame: (f) => {
        stats.add(f);
        jitter.push(f);
      },
      onError: log,
    });
    log("session closed");
  } finally {
    clearInterval(timer);
    jitter.close();
    decoder.close();
    try {
      wt.close();
    } catch {
      // already closed or failed
    }
  }
}

// Reconnect forever, so restarting the server doesn't need a page reload.
(async () => {
  if (typeof WebTransport === "undefined") {
    status.textContent = "this browser has no WebTransport";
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
