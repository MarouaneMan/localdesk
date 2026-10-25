import { errorText, receive } from "./connection";
import { Stats, type Snapshot } from "./stats";

const SERVER_URL = `https://${location.hostname}:4433/`;

const $ = (id: string) => document.getElementById(id)!;
const status = $("status");
const counter = $("counter");
const table = $("stats");
const logEl = $("log");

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

function render(s: Snapshot, rttMs: number | null): void {
  counter.textContent = String(s.lastSeq);
  const rows: [string, string][] = [
    ["fps", s.fps.toFixed(1)],
    ["bitrate", `${s.mbps.toFixed(1)} Mbit/s`],
    ["keyframes/s", String(s.keyframes)],
    ["delay above best", `avg ${s.delayAvgMs.toFixed(1)} ms · max ${s.delayMaxMs.toFixed(1)} ms`],
    ["jitter", `${s.jitterMs.toFixed(2)} ms`],
    ["rtt", rttMs === null ? "n/a" : `${rttMs.toFixed(1)} ms`],
    ["received", String(s.received)],
    ["out of order", String(s.outOfOrder)],
    ["missing", String(s.missing)],
    ["corrupt", String(s.corrupt)],
  ];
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
  const timer = setInterval(async () => render(stats.snapshot(), await rtt(wt)), 1000);
  try {
    wt.ready.then(
      () => {
        status.textContent = "connected";
        log("connected");
      },
      () => {}, // the failure is reported by receive() below
    );
    await receive(wt, { onFrame: (f) => stats.add(f), onError: log });
    log("session closed");
  } finally {
    clearInterval(timer);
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
