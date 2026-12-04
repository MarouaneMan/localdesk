# LocalDesk

C++ streaming server + browser client over WebTransport, plus an HLS stream with audio for TVs.

```
src/proto          wire format (frame header, control messages), shared with web/src/protocol.ts
src/transport      WebTransport (udp, ngtcp2 + own HTTP/3 layer) + WebSocket (tcp, OpenSSL) server on one
                   port: frames out, control messages in
src/server         the `localdesk` binary: CLI, frame sources (live screen, H.264 file loop or fake frames),
                   send loop, page server, status socket, TV stream
src/h264           Annex B splitter
src/capture        screen capture: GNOME portal + PipeWire DMA-BUFs → scaled frames in CUDA;
                   audio: PipeWire capture of the default output's monitor
src/tray           `localdesk-tray`: top-bar icon (StatusNotifierItem + dbusmenu over GDBus) + GTK4 window
src/hls            TV stream pieces: AAC (libfdk-aac), audio timeline, MPEG-TS muxer, segments + playlist
src/gpu            C library (EGL, GL, CUDA driver API, NVENC) behind a small C++ wrapper
src/common         logging, threads plumbing (Channel, Watch, Wakeup), files, sockets
tools/             development tools (capture, encode, audio, HLS mux, H.264 split)
tests/             unit tests
web/               Vite + TypeScript client: jitter buffer → WebCodecs decoder → canvas
scripts/make-cert.sh  local CA + server cert for <hostname>.local, in ~/.config/localdesk
```

Threads, no async: each client has a thread for its send loop (WebSocket: plus one for its
socket); WebTransport runs on one UDP thread; capture, TV stream, page server and status socket
have their own. The tray runs everything on the GLib main loop.

## Install from a release (Ubuntu 24.04 or newer)

Needs GNOME on Wayland and an NVIDIA GPU with the proprietary driver (CUDA + NVENC come
with it). Download `localdesk_<version>_amd64.deb` from the
[releases](https://github.com/MarouaneMan/localdesk/releases), then:

```sh
sudo apt install ./localdesk_*_amd64.deb
/usr/share/localdesk/make-cert.sh   # once: CA + cert for <hostname>.local in ~/.config/localdesk
localdesk-tray                       # or LocalDesk in Activities
```

Then trust `~/.config/localdesk/ca.crt` on each phone (see Run below). Building a package:
`scripts/make-deb.sh` writes `dist/localdesk_<version>_amd64.deb`.

## Build from source

```sh
# C++23 (g++ 14 or newer), Meson.
# libffmpeg-nvenc-dev: nvEncodeAPI.h (libnvidia-encode.so.1 itself comes with the driver)
# libngtcp2-*, libnghttp3-dev: QUIC (WebTransport); nghttp3 only for its QPACK decoder
sudo apt install g++ meson ninja-build pkg-config python3 \
    libpipewire-0.3-dev libspa-0.2-dev libegl-dev libffmpeg-nvenc-dev libgtk-4-dev \
    libwayland-dev wayland-protocols libssl-dev libngtcp2-dev libngtcp2-crypto-ossl-dev \
    libnghttp3-dev libfdk-aac-dev nlohmann-json3-dev libcli11-dev
```

Plus the CUDA toolkit for the headers (and nvcc, later). Only the toolkit, not the
`cuda`/`cuda-drivers` packages, which would replace the NVIDIA driver:

```sh
wget https://developer.download.nvidia.com/compute/cuda/repos/ubuntu2604/x86_64/cuda-keyring_1.1-1_all.deb
sudo dpkg -i cuda-keyring_1.1-1_all.deb && sudo apt update
sudo apt install cuda-toolkit-13-4     # headers from /usr/local/cuda, or meson setup -Dcuda-toolkit=...
```

```sh
meson setup build        # once
meson compile -C build   # everything: localdesk, localdesk-tray, tools, tests
meson test -C build      # unit tests
sudo meson install -C build   # localdesk and localdesk-tray in /usr/local/bin
```

## Run

```sh
scripts/make-cert.sh                       # once: CA + cert for <hostname>.local in ~/.config/localdesk
meson compile -C build && sudo meson install -C build   # installs `localdesk` in /usr/local/bin
localdesk                                  # streams the screen
```

`localdesk` serves the page itself on `https://<hostname>.local:8443` (and prints the URL);
the stream goes over udp/tcp 4433. Open it on a device that trusts
`~/.config/localdesk/ca.crt`. The page reconnects when the server restarts. The `stats`
button toggles the stats panel. Rerun the install line to update the binary.

The page is built into the binary: building runs `npm ci` (first time) and `npm run build`
in `web/` when something there changed, so it needs Node.js and npm.

Working on it: `build/localdesk [options]` runs the binary from the build directory.
`cd web && npm run dev` serves the client on `https://<hostname>.local:8444` and reloads the
page on every save; the server keeps running as usual (`--web-port 0` turns its own page off).

## Top bar (`localdesk-tray`)

```sh
localdesk-tray      # installed next to localdesk; or LocalDesk in Activities; --start starts the server too
```

An icon in GNOME's top bar (through Ubuntu's AppIndicator extension) that starts and stops
`localdesk` and shows what it's doing:

![Tray icon states](docs/tray-icons.png)

![Status and logs window](docs/tray-window.png)

- Color: grey stopped, yellow starting/stopping (a first start waits on the share dialog),
  green running with nobody, blue a phone is connected, orange the TV is watching, red it
  failed. A badge counts viewers (phones + TVs).
- Menu: state, Start/Stop, who's connected (IP, WebSocket/WebTransport/TV, for how long),
  Status and logs…, Open the page, Copy the TV link, Start at login, Quit (stops the server).
- Window (double click or "Status and logs…"): the same, plus the live log (warnings orange,
  errors red, the tray's own lines blue). Closing it only hides it.
- The server's output goes to `~/.local/state/localdesk/localdesk.log` (previous runs kept as
  `.log.1` … `.log.3`), so a crash's log survives it.
- A `localdesk` started from a terminal shows up too and can be stopped from the tray; its
  log stays in the terminal. Launching the tray again opens the running one's window.
- First run adds `~/.local/share/applications/dev.localdesk.Tray.desktop` (Activities);
  "Start at login" writes the same entry to `~/.config/autostart/`.

The images are generated, with made-up data: `localdesk-tray --screenshot docs/tray-window.png`
renders the window, and `build/tests manual_dump_icons` writes the icons (as PPM, to
`/tmp/localdesk-icons`).

The tray learns the state from the server's status socket, `$XDG_RUNTIME_DIR/localdesk.sock`
(0600): one JSON line (`status::Snapshot`, src/proto/status.h) on connect and on every change; writing
`stop` shuts the server down like Ctrl+C. A second `localdesk` refuses to start while one
answers there.

## TV stream (HLS)

The same `localdesk` also serves the screen **with sound** as HLS over plain HTTP, for TV and
IPTV apps (replaces OBS's custom FFmpeg HLS output + `python3 -m http.server`):

```
http://<name>:8080/tv.m3u        channel list with one entry ("My PC"), for IPTV apps
http://<name>:8080/stream.m3u8   the live playlist itself, for players that take a URL
```

TVs usually can't resolve `<hostname>.local` (mDNS). Use the PC's IP, or a name from the
router's DNS (a Livebox: DNS tab, "Dns Name" on the PC's row, answered as `<name>.home`; give
the PC a static DHCP lease so the name keeps pointing at it). `tv.m3u` lists the playlist
under whatever host the TV used to fetch it, so the name only has to work once.

Nothing is written to disk: segments are kept in memory (the playlist lists the last 3 of 2 s).
The stream runs only while someone watches: the first playlist or segment request starts it
(the first playlist request waits ~4 s for two segments), and it stops 30 s after the last
request. Fetching `tv.m3u` alone doesn't start it. Delay is ~4–6 s, as with any HLS.

- Video: its own NVENC session on the shared capture, H.264 High at `--hls-fps` (default 60)
  whether or not the screen changes (the last frame repeats), so segments keep coming. Rate
  control is quality-first: VBR aiming at constant quality `--hls-cq` (23), capped at
  `--hls-max-bitrate` (10 Mbit/s) with a 1 s buffer, spatial AQ; an IDR starts every segment. A
  still desktop takes ~1–3 Mbit/s, fast camera pans (football) go up to the cap.
- Audio: what the PC plays (the default output's monitor, PipeWire resamples to 48 kHz
  stereo), AAC-LC at `--hls-audio-bitrate` (160 kbit/s). The sample count is the audio clock,
  checked against the wall clock: gaps (output switched, no audio at all) get silence, and a
  sound card running fast loses samples, so audio stays within 150 ms of the video.
- Broadcasts at 50 fps (most European football) judder slightly at 60; `--hls-fps 50` fixes it.
- `--hls-port 0` turns the TV stream off. It needs `--source screen`.

Server options:

```sh
localdesk                                                   # live screen, H.264 1080p, CBR 16 Mbit/s, clicks
localdesk --view-only                                       # no pointer control
localdesk --hls-fps 50 --hls-max-bitrate 15000000           # TV stream at 50 fps, higher cap
localdesk --hls-port 0                                      # no TV stream
localdesk --bitrate 8000000 --size native                   # no downscale (2560x1440 here)
localdesk --source fake                                     # undecodable fake frames (transport only)
localdesk --source file --file other.h264                   # Annex B with AUDs; every IDR needs its SPS/PPS
localdesk --source file --chaos-delay-ms 30 --chaos-every 10   # write every 10th frame 30 ms late
```

`--fps` (default 60) paces the file and fake sources. The screen source sends a frame each
time GNOME delivers one (only when the screen changes), and answers a keyframe request
right away by encoding the newest frame as an IDR, even when the screen is idle. Each client
gets its own encoder; there is one capture for the server. An IDR also goes out every 10 s.
Ctrl+C stops the capture (GNOME's sharing indicator goes away) and ends the sessions.

Input (web/src/trackpad.ts), like a laptop trackpad: one finger moves the desktop pointer
(with acceleration), tap = left click at the pointer, long press (500 ms) = right click at the
pointer. Pinch zooms the picture on the phone only (1–6×), two fingers pan, and while zoomed
the view follows the pointer. The stats button shows the stats panel (hidden by default). The screen source asks GNOME for screen + pointer control in one RemoteDesktop portal
session (one dialog the first time; its restore token is
`~/.local/state/localdesk/restore_token_remote`). `--view-only` uses a plain ScreenCast
session instead (token `restore_token`).

Transports: the page uses WebSocket (wss, TCP 4433) on WebKit (every iOS browser, Safari on
macOS) and WebTransport (UDP 4433) elsewhere; `?transport=ws` / `?transport=wt` forces one.
WebKit's WebTransport never tops up QUIC's connection flow-control credit, so its sessions
freeze after ~16 MiB (see STATUS.md). Desktop Chrome/Brave refuse WebTransport certificates
from a local CA ("TLS handshake failed (alert 46)", certificate unknown, in the server log): enable
`brave://flags/#webtransport-developer-mode` (or `chrome://flags/...`) on that machine, or
use `?transport=ws`. WebSocket: one binary message per frame (same header),
control messages back as binary messages; frames always arrive in order.

How the client handles late frames (`web/src/jitter.ts`): frames are released in
order as soon as the next one is there. If one is missing, the frames after it
wait up to 50 ms. Then the client jumps to a later keyframe if it already has one,
or asks the server for one. The server's file source answers by skipping ahead to
the file's next keyframe.

## Screen capture

```sh
build/grab [--seconds 5] [--png shot.png] [--verbose]
```

The first run shows GNOME's screen-share dialog. The restore token is saved in
`~/.local/state/localdesk/restore_token`, so later runs start without it (delete the file to
pick again). `grab` prints the negotiated format and DMA-BUF modifier, then fps and frame
intervals per second. GNOME only sends a frame when the screen changes, so move the mouse.
`--png` copies one frame to the CPU (debug only). `--size` as for the server.

```sh
build/encode [--seconds 10] [--out screen.h264] [--png small.png] \
    [--size 1920x1080|native] [--bitrate 16000000]
ffplay screen.h264
```

`encode` encodes each captured frame with NVENC and prints per second: fps, encode time,
bytes per frame, bitrate and keyframes (~2.8 ms per 1080p frame, ~4.9 ms at 1440p, RTX 3070).

How a frame gets into CUDA (`src/gpu/gpu.c`): GNOME's DMA-BUF is imported as an
EGLImage and bound to a GL texture. CUDA refuses to register that texture (and the EGLImage),
so a GL blit (`glBlitFramebuffer`, bilinear) scales it into one of 3 GL-allocated textures
that CUDA registered once (1920x1080 by default; with `--size native` the slots follow the
screen size and the blit is 1:1). Readers lock the newest slot and read it as a `CUarray`.
The blit converts by channel, so the slots hold R, G, B, x bytes, not GNOME's BGRx.

Encoding (`src/gpu/enc.c`): NVENC (loaded with `dlopen`) registers each slot's
`CUarray` once and reads it as `ABGR` (R in the low byte), converting to YUV 4:2:0 itself
(BT.709, limited range, signalled in the VUI). H.264 High, preset P4 + ultra-low-latency
tuning, CBR with a one-frame VBV at a nominal 60 fps, no B-frames, AUD before each frame,
SPS/PPS before each IDR. `gpu_enc_frame` is synchronous (Linux NVENC has no async mode).

```sh
build/audio [--seconds 5]   # audio capture: samples/s and peak level
```

## Tools

```sh
meson test -C build                                   # unit tests (build/tests [name filter] runs them directly)
cd web && npm test                                    # jitter buffer tests
build/h264-split test-data/test.h264
build/hls-mux test-data/test.h264 /tmp/hls [fps] [secs]   # HLS path offline (H.264 file + tone)
ffmpeg -v error -i /tmp/hls/stream.m3u8 -f null -                             # ...then decode it: no output = clean
```

## License

MIT, see [LICENSE](LICENSE).
