# Status (2026-10-25)

Live desktop → iPhone works: the GNOME desktop streams to the phone at 1080p over WebSocket,
and the phone controls it like a trackpad (pointer, left/right click), can pinch-zoom the
picture and suspend the PC. Confirmed on the iPhone: streaming, clicks, suspend.

## Pipeline

GNOME RemoteDesktop portal (screen + pointer) → PipeWire DMA-BUF → EGL/GL blit (downscale) →
CUDA `CUarray` → NVENC H.264 → WebSocket (iOS) or WebTransport (others) → web page (jitter
buffer → WebCodecs → canvas). Touch input goes back as control messages → portal pointer
events.

| Step | State |
|------|-------|
| 1. Transport + web client (file source) | done |
| 2. Real H.264 playback, jitter buffer, keyframe requests | done |
| 3. Screen capture into CUDA | done |
| 4. Downscale + NVENC + `--source screen` | done |
| 5. WebSocket for WebKit (iOS) | done (WebKit's WebTransport freezes after ~16 MiB) |
| 6. Input: trackpad pointer, clicks, pinch zoom; suspend button | done |
| 7. TV stream: HLS with audio over HTTP :8080, on demand (replaces OBS) | works live (checked with curl/ffprobe); not yet tried on the TV |

Run: `localdesk` (installed with `cargo install --path crates/server`; `--size native`, `--bitrate`, `--view-only`;
see README); the server serves the page on :8443 itself.

## Measured

RTX 3070, driver 595.99, 2560×1440 desktop:

- Encode: ~2.8 ms per 1080p frame, ~4.9 ms at 1440p (`--size native`); first frame ~29 ms.
- Frame rate follows GNOME (frames only when the screen changes): 4–35 fps seen.
- CBR 16 Mbit/s target; a mostly static desktop uses 1–3 Mbit/s.
- Colors: BT.709 limited range, checked against a PNG of the slot.
- Text at 1080p: readable, slightly soft (bilinear). Native size is sharp.
- WebSocket (Node test client, file source): 36 MiB / 1500 frames at 60 fps, 0 out of order.

## WebKit WebTransport bug (why iOS uses WebSocket)

iPhone browsers never top up QUIC's connection receive budget (MAX_DATA), so a WebTransport
session can't receive more than ~16 MiB in total, across all streams (≈8 s at 16 Mbit/s).
Every iOS browser is affected (all are WebKit). Seen here: two file-source sessions stalled
on exactly the frame where the total passed 16,777,216 bytes. Reported as WebKit bug 319818
(via GitHub issues; no fix seen as of 2026-10-25):
https://github.com/ExaDev/wire-mesh/issues/287,
https://github.com/Eyevinn/moqlivemock/pull/152,
https://github.com/moq-dev/moq/pull/3655.

So the page uses WebSocket on WebKit (`?transport=wt` forces WebTransport to recheck the bug:
the file source freezing after ~11 s means it's still there). WebSocket is TCP: a lost packet
delays everything behind it. Alternatives considered if that becomes a problem:

1. **Rotate WebTransport sessions** before ~12 MiB (new session starts with an IDR, switch
   once it decodes). Reconnect + extra keyframe every ~6–8 s.
2. **Datagrams** (not flow-controlled): needs fragmentation (~1200 B pieces), pacing, and loss
   recovery: retransmission (NACK, one RTT per loss, recommended first) or Reed-Solomon FEC
   (constant 10–25% overhead, fails on bursts). First test that WebKit datagrams survive past
   16 MiB, and measure real Wi-Fi loss.

## How things work (pointers into the code)

- `crates/gpu/csrc/gpu.c`: `glBlitFramebuffer` scales into 3 slots (1920×1080 default;
  `--size native` = screen size, blit 1:1). Slots hold **R, G, B, x** bytes.
- `crates/gpu/csrc/enc.c`: NVENC, `dlopen`ed, headers from `libffmpeg-nvenc-dev`. Reads the
  slot `CUarray` as `ABGR`. High profile, P4 + ultra-low-latency, CBR (one-frame VBV at
  nominal 60 fps), no B-frames, IDR on request + every 10 s, SPS/PPS before each IDR, AUDs.
- `crates/capture/src/portal.rs`: one RemoteDesktop session carries the screen cast and the
  pointer (token `~/.local/state/localdesk/restore_token_remote`); `--view-only` uses a
  ScreenCast session (`restore_token`). `Input`: one worker task applies moves/clicks in
  order, keeping only the newest of queued moves.
- `crates/server/src/screen_source.rs`: one capture, one encoder per session, frame sent when
  GNOME delivers one; keyframe request re-encodes the newest frame at once.
  `power.rs`: suspend via logind D-Bus (no root; allowed only with input, not `--view-only`).
- `crates/transport`: WebTransport (UDP 4433) and WebSocket over TLS (TCP 4433, same cert),
  same `Session` API. A client that reads nothing for 2 s ends its session.
- `crates/proto` + `web/src/protocol.ts`: frame header; control messages RequestKeyframe,
  Click, Move, Suspend.
- `web/src/trackpad.ts`: one finger = relative pointer with acceleration (the page keeps the
  pointer position and sends it absolute; it starts at the center), tap = left click, long
  press = right click (both at the pointer), pinch zoom 1–6× + two-finger pan, view follows
  the pointer. Tuning constants at the top.
- `web/src/main.ts`: transport choice, stats panel (hidden by default), suspend button with a
  confirm dialog, keep-awake (wake lock, else a muted looping 2×2 px video, since iOS Safari
  refuses the wake lock).

## Pitfalls learned

- `glBlitFramebuffer` converts by channel (unlike `glCopyImageSubData`, which copies bytes),
  so the slots are RGBx, not GNOME's BGRx. Telling NVENC `ARGB` swapped red/blue; a PNG dump
  with the same wrong assumption hid it in the first color check.
- CBR assumes the nominal 60 fps, so each frame gets at most bitrate/60. At GNOME's lower
  rates the stream stays under `--bitrate`; busy frames may look worse than the bitrate allows.
- iOS: the wake lock is refused by Safari (and only sometimes granted by Brave); the looping
  video keeps the screen on.

## TV stream (HLS), 2026-11-14

Replaces OBS (custom FFmpeg output: `hls`, nvenc 6 Mbit/s CBR, 1080p60) + `python3 -m
http.server 8080`. Pipeline: shared capture slot → second NVENC session (quality mode) on a
fixed fps clock; PipeWire sink monitor → `hls::audio::AudioTrack` (gap fill / drift drop) →
FDK AAC; `hls::segment::Segmenter` cuts MPEG-TS at the IDR that starts each 2 s window;
`Playlist` keeps 7 segments, lists 3; served by `crates/server/src/hls.rs` (plain HTTP).

Checked so far:
- Offline (`cargo run -p hls --example mux`, test.h264 + tone): ffmpeg decodes the playlist with
  no errors; audio packets exactly 21.33 ms apart, video 16.67 ms, segments 2.000 s; ffprobe
  sees H.264 High + AAC LC 48 kHz stereo 159 kbit/s.
- NVENC accepts the quality config (P5 + high-quality tuning, VBR, CQ 23, cap 20 Mbit/s, no
  lookahead) at 60 and 50 fps (driver API 13.0).
- Audio capture: steady 48 kHz in 1024-sample chunks, also while nothing plays (the sink keeps
  running while we're linked to its monitor).

- Live (installed binary): a cold `GET /stream.m3u8` answers in 4.0 s with 2 segments;
  segments are 1080p60 H.264 + AAC, 2.000 s each; the picture follows the screen (the top-bar
  clock changes within every segment), audio present; a still desktop ≈ 0.7 Mbit/s.

Not checked yet:
- Encode time per frame in quality mode next to an iPhone session, real bitrate on
  football, A/V sync by eye (the logs print fps, Mbit/s, encode ms, silence added).
- The TV app with `tv.m3u` using `<hostname>.local`; many TVs can't resolve mDNS. If not, use
  the IP in the TV app or make tv.m3u use the request's Host header.

## Open items

- Landscape centering fix (video pinned to the screen edges, page zoom blocked) not confirmed
  on the iPhone; the page logs a `layout:` line after each rotation to debug it.
- After the PC resumes from suspend, not checked whether the capture continues (restart the
  server if the picture stays frozen).
- Page log shows "unhandled: WebTransportError" when a WebTransport session ends. Cosmetic.
- Encoding runs in each session's tokio task (~3 ms); not measured whether it delays sends.
- Not checked on the iPhone yet: tearing (drag a window, scroll fast; if split frames, look at
  PipeWire explicit sync `SPA_META_SyncTimeline`), latency (clock photo), recovery time.
- Not built (not needed yet): drag (press-move-release), scrolling, keyboard.
- Later ideas: sharper downscale (NPP supersampling or an area kernel); cursor as metadata
  drawn by the client (lower pointer latency).
