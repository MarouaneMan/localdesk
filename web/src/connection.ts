import { decodeHeader, encodeRequestKeyframe, HEADER_LEN, type FrameHeader } from "./protocol";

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

/**
 * Waits for the session, then delivers every frame as soon as its stream is fully read.
 * Streams are read concurrently, so frames can be delivered out of order.
 * Resolves when the session closes; rejects if it can't connect.
 */
export async function receive(wt: WebTransport, handlers: Handlers): Promise<void> {
  await wt.ready;
  const reader = wt.incomingUnidirectionalStreams.getReader();
  for (;;) {
    const { value: stream, done } = await reader.read();
    if (done) return;
    readFrame(stream).then(handlers.onFrame, (e) => handlers.onError(`frame: ${errorText(e)}`));
  }
}

async function readFrame(stream: ReadableStream<Uint8Array>): Promise<Frame> {
  const bytes = new Uint8Array(await new Response(stream).arrayBuffer());
  const arrivalMs = performance.now();
  const header = decodeHeader(bytes);
  return { header, payload: bytes.subarray(HEADER_LEN), arrivalMs };
}

export interface Control {
  requestKeyframe(): void;
}

/**
 * Opens the control stream once the session is up. Messages sent before
 * then are queued. The stream stays open for the whole session.
 */
export function openControl(wt: WebTransport, onError: (message: string) => void): Control {
  const writer = wt.ready
    .then(() => wt.createBidirectionalStream())
    .then((s) => s.writable.getWriter());
  let failed = false;
  const fail = (e: unknown) => {
    if (!failed) onError(`control stream: ${errorText(e)}`);
    failed = true;
  };
  writer.catch(fail);
  return {
    requestKeyframe() {
      writer.then((w) => w.write(encodeRequestKeyframe())).catch(fail);
    },
  };
}

export function errorText(e: unknown): string {
  if (e instanceof Error) return `${e.name}: ${e.message}`;
  return String(e);
}
