# LocalDesk

Your Linux desktop on your phone and your TV, over the home network.

![Status and logs window](docs/tray-window.png)

![Tray icon states: stopped, starting, running, 1 phone, 2 TVs, 10+ viewers, failed](docs/tray-icons.png)

- **Phone/tablet:** open a page in the browser and you get the live desktop, encoded on the GPU
  and streamed with well under a millisecond added by the server. The phone works as a
  trackpad: move the pointer, tap to click, pinch to zoom.
- **TV:** the same screen **with sound**, as an HLS stream any TV or IPTV app can play.
- **Top bar:** a GNOME tray icon starts and stops it all and shows who's watching.

Nothing leaves your network: no account, no cloud, no relay. One binary serves the page, the
stream and the TV playlist.

## Requirements

- Linux with **GNOME on Wayland** (screen and pointer go through GNOME's RemoteDesktop portal).
- An **NVIDIA GPU** with the proprietary driver (capture is scaled in CUDA, encoded with NVENC).
- Ubuntu 26.04 or newer for the `.deb` (it needs OpenSSL 3.5 and ngtcp2); any recent distribution
  with those to build from source.
- On the phone: a recent browser that trusts the local CA (see Install). Tested on iPhone.

## Install

Download `localdesk_<version>_amd64.deb` from the
[releases](https://github.com/MarouaneMan/localdesk/releases), then:

```sh
sudo apt install ./localdesk_*_amd64.deb
/usr/share/localdesk/make-cert.sh   # once: a local CA + a cert for <hostname>.local, in ~/.config/localdesk
localdesk-tray                       # or "LocalDesk" in Activities
```

The page is served over HTTPS (browsers require it for WebTransport, WebCodecs and the wake
lock), so each phone must trust the local CA once: send it
`~/.config/localdesk/ca.crt`, install it, and on iOS enable it under Settings → General →
About → Certificate Trust Settings.

## Quick start

1. Click **Start** in the tray menu (or run `localdesk` in a terminal). The first time, GNOME
   asks what to share and whether to allow remote control; the answer is remembered.
2. On the phone, open `https://<hostname>.local:8443` (the tray's "Open the page" and the
   server's log show the exact URL).
3. For the TV, open `http://<pc-ip>:8080/tv.m3u` in an IPTV app (see [TV stream](#tv-stream)).

## Using it from the phone

Like a laptop trackpad (`web/src/trackpad.ts`):

| Gesture | Does |
|---|---|
| one finger | moves the desktop pointer (with acceleration) |
| tap | left click at the pointer |
| long press (500 ms) | right click at the pointer |
| pinch | zooms the picture on the phone (1–6×); the view follows the pointer |
| two fingers | pan while zoomed |

The **stats** button shows frame rate, delay and decode time; the **suspend** button puts the PC to
sleep (after a confirmation). The page keeps the phone's screen on and reconnects by itself
when the server restarts. `localdesk --view-only` turns pointer control (and suspend) off.

## TV stream

```
http://<name>:8080/tv.m3u        channel list with one entry ("My PC"), for IPTV apps
http://<name>:8080/stream.m3u8   the live playlist itself, for players that take a URL
```

- **Names:** TVs usually can't resolve `<hostname>.local` (mDNS). Use the PC's IP, or a name
  from your router's DNS (give the PC a static DHCP lease so it keeps pointing at it).
  `tv.m3u` lists the playlist under whatever host the TV used, so the name only has to work once.
- **On demand:** the stream runs only while someone watches. The first request starts it
  (~4 s to the first two segments), and it stops 30 s after the last request.
- **Delay:** ~4–6 s, as with any HLS. Segments stay in memory, nothing is written to disk.
- **Video:** H.264 High at `--hls-fps` (60), quality-first: constant quality `--hls-cq` (23)
  capped at `--hls-max-bitrate` (10 Mbit/s). A still desktop takes ~1–3 Mbit/s, fast camera
  pans reach the cap. For 50 fps broadcasts (most European football), `--hls-fps 50` avoids judder.
- **Audio:** whatever the PC plays (the default output), AAC-LC at `--hls-audio-bitrate`
  (160 kbit/s), kept within 150 ms of the video.

## The tray

`localdesk-tray` (or LocalDesk in Activities; `--start` also starts the server) puts an icon in
GNOME's top bar, through Ubuntu's AppIndicator extension, and opens its window. Started at login,
it stays in the top bar without the window.

- **Icon:** grey stopped, yellow starting/stopping, green running with nobody, blue a phone is
  connected, orange a TV is watching, red failed. A badge counts viewers.
- **Menu:** state, Start/Stop, who's connected (IP, WebSocket/WebTransport/TV, for how long),
  Status and logs…, Open the page, Copy the TV link, Start at login, Quit.
- **Window** (double click, or "Status and logs…"): the same plus the live log. Closing it only
  hides it.
- The server's log goes to `~/.local/state/localdesk/localdesk.log` (the three previous runs
  are kept as `.log.1` … `.log.3`), so a crash's log survives it.
- A `localdesk` started from a terminal shows up too and can be stopped from the tray.

## Options

```sh
localdesk                                          # live screen, 1080p H.264, CBR 16 Mbit/s, pointer control
localdesk --view-only                              # no pointer control, no suspend
localdesk --bitrate 8000000 --size native          # no downscale (the screen's own size)
localdesk --hls-fps 50 --hls-max-bitrate 15000000  # TV stream at 50 fps, higher cap
localdesk --hls-port 0                             # no TV stream
localdesk --port 4433 --web-port 8443              # stream port (UDP + TCP) and page port
localdesk --help                                   # everything else
```

Testing sources: `--source file --file clip.h264` loops an Annex B H.264 file (with AUDs, and
SPS/PPS before every IDR); `--source fake` sends undecodable frames to exercise the transport
only; `--chaos-delay-ms 30 --chaos-every 10` writes every 10th frame 30 ms late.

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
  B-frames. ~2.8 ms per 1080p frame on an RTX 3070. Each phone gets its own encoder; the
  capture is shared.
- **Transport:** WebTransport (QUIC, UDP 4433) on browsers that support it well, WebSocket
  (TLS, TCP 4433) on WebKit (every iOS browser, Safari on macOS). One stream or message per
  frame; `?transport=ws` / `?transport=wt` forces one.
- **Client** (`web/`): a jitter buffer releases frames in order as soon as the next one is
  there; a missing frame holds the rest for up to 50 ms, then the client jumps to a later
  keyframe or asks for one. WebCodecs decodes to a canvas.
- **Threads, no async:** each phone has a send-loop thread (plus one for its socket on
  WebSocket); all WebTransport runs on one UDP thread; capture, TV stream, page server and
  status socket have their own. The tray runs on the GLib main loop.

The tray talks to the server over `$XDG_RUNTIME_DIR/localdesk.sock` (0600): one JSON line
(`src/proto/status.h`) on connect and on every change; writing `stop` shuts the server down.

## Troubleshooting

- **"TLS handshake failed (alert 46)"** in the server log: the browser doesn't trust the
  certificate. Install `~/.config/localdesk/ca.crt` on that device (on desktop Chrome/Brave:
  Settings → Privacy and security → Security → Manage certificates).
- **Why iPhones use WebSocket:** WebKit's WebTransport never extends QUIC's connection
  flow-control credit (WebKit bug 319818), so a session freezes after exactly 16 MiB in total
  (~8 s at 16 Mbit/s). The page picks WebSocket on WebKit automatically; `?transport=wt` forces
  WebTransport to check whether a new iOS version fixed it.
- **The TV can't find the PC:** use the IP, or a router DNS name, not `<hostname>.local`.
- **GNOME asks to share again:** the answer is stored as a restore token in
  `~/.local/state/localdesk/restore_token_remote` (`restore_token` with `--view-only`). Delete
  it to pick a different screen.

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

`scripts/make-deb.sh` builds the package into `dist/`.

## Development

- `build/localdesk [options]` runs from the build directory.
- `cd web && npm run dev` serves the client on `https://<hostname>.local:8444` with reload on
  save; run the server with `--web-port 0` so it doesn't serve its own copy.
- `cd web && npm test` runs the jitter buffer tests; `build/tests [filter]` runs C++ tests directly.

Tools, built next to the server:

```sh
build/grab [--seconds 5] [--png shot.png]          # capture only: format, modifier, fps
build/encode [--seconds 10] [--out screen.h264]    # capture + NVENC: encode time, bitrate
build/audio [--seconds 5]                          # audio capture: samples/s, peak level
build/h264-split test-data/test.h264               # Annex B splitter
build/hls-mux test-data/test.h264 /tmp/hls         # TV stream offline (H.264 file + tone)
ffmpeg -v error -i /tmp/hls/stream.m3u8 -f null -  # ...then decode it: no output = clean
```

The tray images above are generated with made-up data: `localdesk-tray --screenshot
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

## License

MIT, see [LICENSE](LICENSE).
