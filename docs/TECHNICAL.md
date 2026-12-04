# LocalDesk: technical notes

How it works, how to build it, and how to work on it. For using it, see the
[README](../README.md).

## How it works

```
GNOME portal ─► PipeWire DMA-BUF ─► GL blit (scale) ─► CUDA ─► NVENC H.264 ─┬─► WebTransport / WebSocket ─► phone
  (screen + pointer)                                                         └─► HLS + AAC (PipeWire audio) ─► TV
phone touches ─► control messages ─► portal pointer events
```

- **Capture:** GNOME's DMA-BUF is imported as an EGLImage and scaled by a GL blit into one of
  three textures CUDA registered once. GNOME sends a frame only when the screen changes; each
  one is sent right away, and a keyframe request re-encodes the newest frame at once.
- **Encode:** NVENC, H.264 High, ultra-low-latency tuning, CBR with a one-frame buffer, no
  B-frames, one reference frame, and a header telling the decoder frames are never reordered.
  ~2.8 ms per 1080p frame on an RTX 3070. Each phone gets its own encoder; the capture is shared.
- **Transport:** WebTransport (QUIC, UDP 4433) on browsers that support it well, WebSocket
  (TLS, TCP 4433) on WebKit (every iOS browser, Safari on macOS). One stream or message per
  frame; `?transport=ws` / `?transport=wt` forces one. On WebSocket the server keeps no
  backlog: the next frame is encoded only once the last one is on its way, so a slow link gets
  fewer frames, never old ones.
- **Client** (`web/`): a jitter buffer releases frames in order as soon as the next one is
  there; a missing frame holds the rest for up to 50 ms, then the client jumps to a later
  keyframe or asks for one. WebCodecs decodes to a canvas. The page's log lines and a stats
  line every 2 s are sent to the server and appear in its log as `page remote=...`.
- **TV stream:** its own NVENC encoder (constant quality, capped bitrate), AAC from PipeWire's
  default output, MPEG-TS segments in memory. Video timestamps come from capture time, so
  audio and video stay in sync.
- **Threads, no async:** each phone has a send-loop thread (plus one for its socket on
  WebSocket); all WebTransport runs on one UDP thread; capture, TV stream, page server and
  status socket have their own. The tray runs on the GLib main loop.
- **Tray:** a StatusNotifierItem + dbusmenu over GDBus, and a GTK4 window. It talks to the
  server over `$XDG_RUNTIME_DIR/localdesk.sock` (0600): one JSON line (`src/proto/status.h`) on
  connect and on every change; writing `stop` shuts the server down.

### Why iPhones use WebSocket

WebKit's WebTransport never extends QUIC's connection flow-control credit (WebKit bug 319818),
so a session freezes after exactly 16 MiB in total (~8 s at 16 Mbit/s). The page picks
WebSocket on WebKit automatically; `?transport=wt` forces WebTransport to check whether a new
iOS version fixed it.

## Build from source

```sh
# C++23 (g++ 14 or newer), Meson, Node.js + npm (the page is built into the binary)
sudo apt install g++ meson ninja-build pkg-config python3 nodejs npm \
    libpipewire-0.3-dev libspa-0.2-dev libegl-dev libffmpeg-nvenc-dev libgtk-4-dev \
    libwayland-dev wayland-protocols libssl-dev libngtcp2-dev libngtcp2-crypto-ossl-dev \
    libnghttp3-dev libfdk-aac-dev nlohmann-json3-dev libcli11-dev
```

Plus the CUDA toolkit, for its headers. Install only the toolkit, not the `cuda` or
`cuda-drivers` packages, which would replace the NVIDIA driver:

```sh
wget https://developer.download.nvidia.com/compute/cuda/repos/ubuntu2604/x86_64/cuda-keyring_1.1-1_all.deb
sudo dpkg -i cuda-keyring_1.1-1_all.deb && sudo apt update
sudo apt install cuda-toolkit-13-4     # found in /usr/local/cuda, or meson setup -Dcuda-toolkit=...
```

```sh
meson setup build             # once
meson compile -C build        # localdesk, localdesk-tray, tools, tests
meson test -C build           # unit tests
scripts/make-cert.sh          # once: CA + cert for <hostname>.local in ~/.config/localdesk
sudo meson install -C build   # into /usr/local/bin
```

`scripts/make-deb.sh` builds the package into `dist/`. Rebuilding the same version needs
`sudo apt install --reinstall ./dist/localdesk_<version>_amd64.deb`.

## Development

- `build/localdesk [options]` runs from the build directory.
- `cd web && npm run dev` serves the client on `https://<hostname>.local:8444` with reload on
  save; run the server with `--web-port 0` so it doesn't serve its own copy.
- `cd web && npm test` runs the jitter buffer tests; `build/tests [filter]` runs C++ tests directly.

Testing sources: `--source file --file clip.h264` loops an Annex B H.264 file (with AUDs, and
SPS/PPS before every IDR); `--source fake` sends undecodable frames to exercise the transport
only; `--chaos-delay-ms 30 --chaos-every 10` writes every 10th frame 30 ms late.

Tools, built next to the server:

```sh
build/grab [--seconds 5] [--png shot.png]          # capture only: format, modifier, fps
build/encode [--seconds 10] [--out screen.h264]    # capture + NVENC: encode time, bitrate
build/audio [--seconds 5]                          # audio capture: samples/s, peak level
build/h264-split test-data/test.h264               # Annex B splitter
build/hls-mux test-data/test.h264 /tmp/hls         # TV stream offline (H.264 file + tone)
ffmpeg -v error -i /tmp/hls/stream.m3u8 -f null -  # ...then decode it: no output = clean
```

The tray images in the README are generated with made-up data: `localdesk-tray --screenshot
docs/tray-window.png`, and `build/tests manual_dump_icons` (icons as PPM in `/tmp/localdesk-icons`).

### Layout

```
src/proto       wire format (frame header, control messages), shared with web/src/protocol.ts
src/transport   WebTransport (ngtcp2 + own HTTP/3 layer) and WebSocket (OpenSSL) on one port, HTTP parser
src/server      the localdesk binary: CLI, sources (screen, file, fake), send loop, page, status socket, TV
src/capture     GNOME portal + PipeWire screen capture into CUDA; PipeWire audio capture
src/gpu         C library: EGL, GL, CUDA driver API, NVENC
src/hls         TV stream: AAC, audio timeline, MPEG-TS muxer, segments + playlist
src/tray        localdesk-tray: StatusNotifierItem + dbusmenu over GDBus, GTK4 window
src/h264        Annex B splitter
src/common      logging, thread plumbing, file descriptors, files, sockets
web/            Vite + TypeScript client: jitter buffer → WebCodecs → canvas
tools/, tests/  development tools, unit tests
```
