# Status (2026-12-04)

## C++ port (branch cpp-port), 2026-12-04

The Rust crates are replaced by C++23 (Meson). Same CLI, wire format, status socket JSON,
log lines and behaviour; the GPU C code is unchanged. Threads instead of tokio: one send-loop
thread per client, one I/O thread per WebSocket, one UDP thread for all WebTransport
connections. WebTransport: ngtcp2 + our own HTTP/3/WebTransport layer (nghttp3 only for QPACK).
The tray uses GDBus for StatusNotifierItem + dbusmenu (was ksni). Not ported: the
`pw_timing` and `probe` examples (the browser bench below replaces probe).

Checked: 27 unit tests (the Rust ones, plus a few); headless Chrome over WebTransport and
WebSocket (every frame, in order, keyframe request seen); live screen sessions on both
transports; TV stream on the real screen (cold playlist 4.0 s, 1080p60 + AAC, ffmpeg decodes
it, 4.6 ms encode, audio S16LE 48 kHz); hls-mux output decodes; tray: icon registers, menu,
Start (child + log), Stop and Quit over the status socket, window screenshot.

Latency, C++ vs Rust (headless Chrome on the same PC, loopback, 60 fps, 20 s runs, 2 rounds;
delay of each frame over the fastest one, in ms, as the page's stats compute it):

| source, transport | p50 C++ / Rust | p99 C++ / Rust | keyframes C++ / Rust | server CPU s C++ / Rust |
|---|---|---|---|---|
| file (H.264, 11.8 Mbit/s), WebTransport | 0.17 / 0.21 | 0.43 / 0.48 | 0.41 / 0.39 | 0.21 / 0.25 |
| file, WebSocket | 0.13 / 0.17 | 0.33 / 1.53 | 0.20 / 0.32 | 0.14 / 0.12 |
| fake (300 KB keyframes, 26 Mbit/s), WebTransport | 0.34 / 0.32 | 1.36 / 2.18 | 1.44 / 1.40 | 0.28 / 0.36 |
| fake, WebSocket | 0.21 / 0.21 | 0.69 / 0.52 | 0.69 / 0.54 | 0.18 / 0.13 |
| fake at 240 fps (104 Mbit/s), WebTransport | 0.26 / 0.24 | 1.32 / 1.22 | 1.34 / 1.23 | 0.70 / 0.88 |
| fake at 240 fps, WebSocket | 0.16 / 0.14 | 0.63 / 0.49 | 0.64 / 0.49 | 0.38 / 0.24 |

No frame lost or out of order in any run. The two are within ~0.1 ms of each other; loopback
doesn't exercise congestion control or Wi-Fi loss. The first WebTransport version sent one
UDP packet per syscall and was ~0.7 ms slower on 300 KB keyframes; UDP GSO (as quinn does)
closed that.


Live desktop → iPhone works: the GNOME desktop streams to the phone at 1080p over WebSocket,
and the phone controls it like a trackpad (pointer, left/right click), can pinch-zoom the
picture and suspend the PC. Confirmed on the iPhone: streaming, clicks, suspend.

The TV gets the screen with sound as HLS (`http://nox.home:8080/tv.m3u`, watched on the TV),
and `localdesk-tray` starts/stops it all from the top bar.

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
| 7. TV stream: HLS with audio over HTTP :8080, on demand (replaces OBS) | works, watched on the TV |
| 8. Top-bar tray (`localdesk-tray`): start/stop, colored icon + viewer badge, connections, GTK log window | works (checked live) |

Run: `localdesk` (built with Meson, installed with `meson install -C build`; `--size native`, `--bitrate`,
`--view-only`; see README); the server serves the page on :8443 itself.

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

- `src/gpu/gpu.c`: `glBlitFramebuffer` scales into 3 slots (1920×1080 default;
  `--size native` = screen size, blit 1:1). Slots hold **R, G, B, x** bytes.
- `src/gpu/enc.c`: NVENC, `dlopen`ed, headers from `libffmpeg-nvenc-dev`. Reads the
  slot `CUarray` as `ABGR`. High profile, P4 + ultra-low-latency, CBR (one-frame VBV at
  nominal 60 fps), no B-frames, IDR on request + every 10 s, SPS/PPS before each IDR, AUDs.
- `src/capture/portal.cpp`: one RemoteDesktop session carries the screen cast and the
  pointer (token `~/.local/state/localdesk/restore_token_remote`); `--view-only` uses a
  ScreenCast session (`restore_token`). `Input`: one worker thread applies moves/clicks in
  order, keeping only the newest of queued moves.
- `src/server/source.cpp`: the per-session send loop (one thread per client, woken by the
  control channel and the capture) and the sources. Screen: one capture, one encoder per
  session, frame sent when GNOME delivers one; keyframe request re-encodes the newest frame at
  once. `power.cpp`: suspend via logind D-Bus (no root; allowed only with input, not
  `--view-only`).
- `src/transport`: WebTransport (UDP 4433) and WebSocket over TLS (TCP 4433, same cert),
  same `Session` API. A client that reads nothing for 2 s ends its session.
  - `wt.cpp`: ngtcp2 (QUIC, OpenSSL 3.5 QUIC TLS) on one thread with a poll loop. HTTP/3 and
    WebTransport (draft-02 framing, what Chrome and WebKit speak) are our own: SETTINGS, the
    extended CONNECT, `0x54` uni streams and the `0x41` bidi control stream; nghttp3 is used
    only for its QPACK decoder. One uni stream per frame; the oldest stream with data is
    written first, so bytes go out in frame order. Flow-control credit is extended as data
    arrives.
  - `ws.cpp`: one I/O thread per connection (OpenSSL can't read and write one SSL from two
    threads), a 16-frame queue; send_frame blocks up to 2 s when it's full.
- `src/proto` + `web/src/protocol.ts`: frame header; control messages RequestKeyframe,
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
`Playlist` keeps 7 segments, lists 3; served by `src/server/hls_server.cpp` (plain HTTP).

Checked so far:
- Offline (`build/hls-mux`, test.h264 + tone): ffmpeg decodes the playlist with
  no errors; audio packets exactly 21.33 ms apart, video 16.67 ms, segments 2.000 s; ffprobe
  sees H.264 High + AAC LC 48 kHz stereo 159 kbit/s.
- NVENC accepts the quality config (P5 + high-quality tuning, VBR, CQ 23, capped, no
  lookahead) at 60 and 50 fps (driver API 13.0).
- Audio capture: steady 48 kHz in 1024-sample chunks, also while nothing plays (the sink keeps
  running while we're linked to its monitor).

- Live (installed binary): a cold `GET /stream.m3u8` answers in 4.0 s with 2 segments;
  segments are 1080p60 H.264 + AAC, 2.000 s each; the picture follows the screen (the top-bar
  clock changes within every segment), audio present; a still desktop ≈ 0.7 Mbit/s.

- On the TV: plays with sound. The cap started at 20 Mbit/s with a 2 s VBV and the TV
  buffered a lot (the PC is on Wi-Fi); now 10 Mbit/s with a 1 s VBV.
- Names: the TV can't resolve `nox.local` (no mDNS). The Livebox's DNS tab gives the PC a
  name (`nox` → 192.168.1.11, answered as `nox` and `nox.home`), so the TV uses
  `http://nox.home:8080/tv.m3u`; `tv.m3u` lists the playlist under the Host the TV used, so
  `nox.local` never reaches it. Keep a static DHCP lease for 192.168.1.11 (the name follows
  the IP). Not DynDNS: that points at the public IP and would need port 8080 open to the
  internet, with no password on the stream.

Not checked yet:
- Encode time per frame in quality mode next to an iPhone session; whether 10 Mbit/s still
  buffers on football; A/V sync by eye (the logs print fps, Mbit/s, encode ms, silence added).

## Tray, 2026-11-14

`src/tray`: everything on the GLib main loop: GTK4 (window), GDBus (StatusNotifierItem +
com.canonical.dbusmenu, `sni.cpp`), GSubprocess (the child) and GIO (status socket), sharing
`tray::Hub`. The supervisor runs `localdesk` as a child (NO_COLOR, output to
the log file + window), stops it with `stop` on the status socket (SIGINT if the socket isn't
up yet, SIGKILL after 10 s). The server side is `src/server/status.cpp`.

Checked live: tray registers with the AppIndicator host; `--start` launches the server
(restore token, no dialog); a TV fetch shows as a viewer within a second (tooltip "Running, 1
TV", orange icon with badge), dropped with the encoder 30 s after the last request; the
window shows state, links, connections and the log. Quality-mode NVENC: 4.5 ms/frame at a
steady 60 fps, no skipped slots.

Fixed after the first run:
- Stop timed out (SIGKILL after 10 s): the tray wrote `stop` and hung up, the server's first
  snapshot write to it failed and the handler returned before reading the command. Commands
  are now read on their own task; the tray stays connected until the server goes away. A
  test covers write-and-hang-up.
- Busy cursor for ~10 s after a click: GNOME's AppIndicator extension hands over an XDG
  activation token on every click (double click and each menu item) and shows a busy cursor
  until it's used. The window and the browser now get the token; items that open nothing
  (Start, Stop, Copy, Quit) mark it used through `gtk_shell1.set_startup_id`
  (`src/tray/startup.cpp`; GNOME-only, a no-op where the compositor lacks it).

Not checked: a phone session in the tray (code path is the same snapshot), Start at login
after a real login, the failure path (red icon) on a real crash.

## Desktop Chromium and WebTransport

Brave/Chrome on the PC (where the page picks WebTransport) fail with "certificate unknown":
Chromium requires WebTransport certificates to come from a known (public) root, and ours is
the local LocalDesk CA. Seen in a net log: the QUIC handshake is aborted without running the
normal certificate check; `--ignore-certificate-errors-spki-list` does not help.
`brave://flags/#webtransport-developer-mode` (switch `--webtransport-developer-mode`) lifts
the rule: checked with headless Brave, WebTransport then connects. Without the flag:
`?transport=ws`. WebKit (iPhone) accepts the local CA over QUIC. Options if other Chromium
clients matter (Android): fall back to WebSocket in the page when WebTransport fails, or
serve a short-lived (≤14 days, ECDSA) certificate on UDP 4433 and pass its hash as
`serverCertificateHashes`.

## Open items

- Landscape centering fix (video pinned to the screen edges, page zoom blocked) not confirmed
  on the iPhone; the page logs a `layout:` line after each rotation to debug it.
- After the PC resumes from suspend, not checked whether the capture continues (restart the
  server if the picture stays frozen).
- Page log shows "unhandled: WebTransportError" when a WebTransport session ends. Cosmetic.
- Encoding runs on each session's thread (~3 ms), between sends of that session only.
- Not checked on the iPhone yet: tearing (drag a window, scroll fast; if split frames, look at
  PipeWire explicit sync `SPA_META_SyncTimeline`), latency (clock photo), recovery time.
- Not built (not needed yet): drag (press-move-release), scrolling, keyboard.
- Later ideas: sharper downscale (NPP supersampling or an area kernel); cursor as metadata
  drawn by the client (lower pointer latency).
