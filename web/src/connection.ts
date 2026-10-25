import { decodeHeader, HEADER_LEN, type FrameHeader } from "./protocol";

export interface Frame {
  header: FrameHeader;
  payload: Uint8Array;
  /** performance.now() when the last byte arrived. */
  arrivalMs: number;
}

export interface Handlers {
  onFrame(frame: Frame): void;
  onError(message: string): void;
}

export type TransportKind = "WebTransport" | "WebSocket";

/** One session with the server, over either transport. */
export interface Conn {
  readonly kind: TransportKind;
  /** Resolves once connected; rejects if it can't connect. */
  readonly ready: Promise<void>;
  /**
   * Delivers every frame as soon as it's fully read, until the session closes (then it
   * resolves). WebTransport: frames can come out of order. Rejects if it can't connect.
   */
  receive(handlers: Handlers): Promise<void>;
  /** Sends a control message (keyframe request, click). Queued until connected. */
  send(msg: Uint8Array<ArrayBuffer>): void;
  /** Smoothed RTT where the browser reports it. */
  rttMs(): Promise<number | null>;
  close(): void;
}

/**
 * WebSocket on WebKit (all iOS browsers, Safari on macOS), WebTransport elsewhere.
 * WebKit's WebTransport never tops up QUIC's connection flow-control credit, so a session
 * freezes after ~16 MiB. `?transport=ws` or `?transport=wt` forces one.
 */
export function chooseTransport(): TransportKind {
  const forced = new URLSearchParams(location.search).get("transport");
  if (forced === "ws") return "WebSocket";
  if (forced === "wt") return "WebTransport";
  if (typeof WebTransport === "undefined") return "WebSocket";
  // iOS Chrome/Firefox say CriOS/FxiOS (they're WebKit too); desktop Chrome/Edge say Chrome/.
  const ua = navigator.userAgent;
  const webkit = /AppleWebKit\//.test(ua) && !/(Chrome|Chromium|Edg)\//.test(ua);
  return webkit ? "WebSocket" : "WebTransport";
}

export function connect(kind: TransportKind, host: string, port: number, onError: (msg: string) => void): Conn {
  return kind === "WebSocket" ? new WsConn(`wss://${host}:${port}/`) : new WtConn(`https://${host}:${port}/`, onError);
}

class WtConn implements Conn {
  readonly kind = "WebTransport";
  readonly ready: Promise<void>;
  private readonly wt: WebTransport;
  private readonly control: Promise<WritableStreamDefaultWriter<Uint8Array>>;
  private controlFailed = false;

  constructor(url: string, private readonly onError: (msg: string) => void) {
    this.wt = new WebTransport(url);
    this.ready = this.wt.ready;
    // The control stream stays open for the whole session.
    this.control = this.wt.ready.then(() => this.wt.createBidirectionalStream()).then((s) => s.writable.getWriter());
    this.control.catch((e) => this.failControl(e));
  }

  async receive(handlers: Handlers): Promise<void> {
    await this.wt.ready;
    const reader = this.wt.incomingUnidirectionalStreams.getReader();
    for (;;) {
      const { value: stream, done } = await reader.read();
      if (done) return;
      readFrame(stream).then(handlers.onFrame, (e) => handlers.onError(`frame: ${errorText(e)}`));
    }
  }

  send(msg: Uint8Array<ArrayBuffer>): void {
    this.control.then((w) => w.write(msg)).catch((e) => this.failControl(e));
  }

  /** Chrome has no WebTransport getStats yet; Safari reports 0, treated as unknown. */
  async rttMs(): Promise<number | null> {
    try {
      const wt = this.wt as unknown as { getStats?: () => Promise<{ smoothedRtt?: number }> };
      return (await wt.getStats?.())?.smoothedRtt || null;
    } catch {
      return null;
    }
  }

  close(): void {
    try {
      this.wt.close();
    } catch {
      // already closed or failed
    }
  }

  private failControl(e: unknown): void {
    if (!this.controlFailed) this.onError(`control stream: ${errorText(e)}`);
    this.controlFailed = true;
  }
}

async function readFrame(stream: ReadableStream<Uint8Array>): Promise<Frame> {
  const bytes = new Uint8Array(await new Response(stream).arrayBuffer());
  return parseFrame(bytes);
}

function parseFrame(bytes: Uint8Array): Frame {
  const arrivalMs = performance.now();
  const header = decodeHeader(bytes);
  return { header, payload: bytes.subarray(HEADER_LEN), arrivalMs };
}

/** One binary message per frame (header + payload); control messages go the other way. */
class WsConn implements Conn {
  readonly kind = "WebSocket";
  readonly ready: Promise<void>;
  private readonly ws: WebSocket;
  private readonly pending: Uint8Array<ArrayBuffer>[] = [];

  constructor(url: string) {
    this.ws = new WebSocket(url);
    this.ws.binaryType = "arraybuffer";
    this.ready = new Promise((resolve, reject) => {
      this.ws.addEventListener("open", () => resolve(), { once: true });
      // Browsers don't say why a WebSocket failed; the close code is all there is.
      this.ws.addEventListener("close", (e) => reject(new Error(`WebSocket closed before opening (code ${e.code})`)), {
        once: true,
      });
    });
    this.ready.then(
      () => {
        for (const m of this.pending.splice(0)) this.ws.send(m);
      },
      () => {},
    );
  }

  async receive(handlers: Handlers): Promise<void> {
    await this.ready;
    await new Promise<void>((resolve) => {
      this.ws.addEventListener("message", (e: MessageEvent<ArrayBuffer>) => {
        try {
          handlers.onFrame(parseFrame(new Uint8Array(e.data)));
        } catch (err) {
          handlers.onError(`frame: ${errorText(err)}`);
        }
      });
      this.ws.addEventListener("close", () => resolve(), { once: true });
      if (this.ws.readyState === WebSocket.CLOSED) resolve();
    });
  }

  send(msg: Uint8Array<ArrayBuffer>): void {
    if (this.ws.readyState === WebSocket.OPEN) this.ws.send(msg);
    else if (this.ws.readyState === WebSocket.CONNECTING) this.pending.push(msg);
  }

  async rttMs(): Promise<number | null> {
    return null;
  }

  close(): void {
    this.ws.close();
  }
}

export function errorText(e: unknown): string {
  if (e instanceof Error) return `${e.name}: ${e.message}`;
  return String(e);
}
