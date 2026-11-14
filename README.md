# LocalDesk

Rust streaming server + browser client over WebTransport.

```
crates/proto       wire format (frame header, control messages), shared with web/src/protocol.ts
crates/transport   WebTransport (udp) + WebSocket (tcp) server on one port: frames out, control messages in
crates/server      the binary: CLI, frame sources (live screen, H.264 file loop or fake frames), send loop
crates/h264        Annex B splitter
crates/capture     screen capture: GNOME portal + PipeWire DMA-BUFs → scaled frames in CUDA
crates/gpu         C library (EGL, GL, CUDA driver API, NVENC) behind a small Rust wrapper
web/               Vite + TypeScript client: jitter buffer → WebCodecs decoder → canvas
certs/             local CA + server cert for <hostname>.local (scripts/make-cert.sh), gitignored
```

## Install

```sh
sudo apt install libpipewire-0.3-dev libspa-0.2-dev clang libclang-dev pkg-config libegl-dev \
    libffmpeg-nvenc-dev   # nvEncodeAPI.h; libnvidia-encode.so.1 itself comes with the driver
```

Plus the CUDA toolkit for the headers (and nvcc, later). Only the toolkit, not the
`cuda`/`cuda-drivers` packages, which would replace the NVIDIA driver:

```sh
wget https://developer.download.nvidia.com/compute/cuda/repos/ubuntu2604/x86_64/cuda-keyring_1.1-1_all.deb
sudo dpkg -i cuda-keyring_1.1-1_all.deb && sudo apt update
sudo apt install cuda-toolkit-13-4     # build.rs looks in /usr/local/cuda, or $CUDA_PATH
```

## Run

```sh
cargo run -p server                 # WebTransport on udp/4433, loops test-data/test.h264 (run from repo root)
cd web && npm install && npm run dev   # page on https://<hostname>.local:8443
```

Open `https://<hostname>.local:8443` on a device that trusts `certs/ca.crt`.
The page reloads by itself when a file in `web/` changes, and reconnects when the server restarts.
The `stats` button toggles the stats panel.

Server options:

```sh
cargo run -p server -- --source screen                      # live screen, H.264 1080p, CBR 16 Mbit/s, clicks
cargo run -p server -- --source screen --view-only          # no pointer control
cargo run -p server -- --source screen --bitrate 8000000 --size native   # no downscale (2560x1440 here)
cargo run -p server -- --source fake                        # undecodable fake frames (transport only)
cargo run -p server -- --file other.h264                    # Annex B with AUDs; every IDR needs its SPS/PPS
cargo run -p server -- --chaos-delay-ms 30 --chaos-every 10 # write every 10th frame 30 ms late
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
freeze after ~16 MiB (see STATUS.md). WebSocket: one binary message per frame (same header),
control messages back as binary messages; frames always arrive in order.

How the client handles late frames (`web/src/jitter.ts`): frames are released in
order as soon as the next one is there. If one is missing, the frames after it
wait up to 50 ms. Then the client jumps to a later keyframe if it already has one,
or asks the server for one. The server's file source answers by skipping ahead to
the file's next keyframe.

## Screen capture

```sh
cargo run -p capture --example grab -- [--seconds 5] [--png shot.png] [--verbose]
```

The first run shows GNOME's screen-share dialog. The restore token is saved in
`~/.local/state/localdesk/restore_token`, so later runs start without it (delete the file to
pick again). `grab` prints the negotiated format and DMA-BUF modifier, then fps and frame
intervals per second. GNOME only sends a frame when the screen changes, so move the mouse.
`--png` copies one frame to the CPU (debug only). `--size` as for the server.

```sh
cargo run -p capture --example encode -- [--seconds 10] [--out screen.h264] [--png small.png] \
    [--size 1920x1080|native] [--bitrate 16000000]
ffplay screen.h264
```

`encode` encodes each captured frame with NVENC and prints per second: fps, encode time,
bytes per frame, bitrate and keyframes (~2.8 ms per 1080p frame, ~4.9 ms at 1440p, RTX 3070).

How a frame gets into CUDA (`crates/gpu/csrc/gpu.c`): GNOME's DMA-BUF is imported as an
EGLImage and bound to a GL texture. CUDA refuses to register that texture (and the EGLImage),
so a GL blit (`glBlitFramebuffer`, bilinear) scales it into one of 3 GL-allocated textures
that CUDA registered once (1920x1080 by default; with `--size native` the slots follow the
screen size and the blit is 1:1). Readers lock the newest slot and read it as a `CUarray`.
The blit converts by channel, so the slots hold R, G, B, x bytes, not GNOME's BGRx.

Encoding (`crates/gpu/csrc/enc.c`): NVENC (loaded with `dlopen`) registers each slot's
`CUarray` once and reads it as `ABGR` (R in the low byte), converting to YUV 4:2:0 itself
(BT.709, limited range, signalled in the VUI). H.264 High, preset P4 + ultra-low-latency
tuning, CBR with a one-frame VBV at a nominal 60 fps, no B-frames, AUD before each frame,
SPS/PPS before each IDR. `gpu_enc_frame` is synchronous (Linux NVENC has no async mode).

## Tools

```sh
cargo test                                            # protocol tests
cd web && npm test                                    # jitter buffer tests
cargo run -p transport --example probe -- [url] [secs]   # command-line client, checks frames, requests one keyframe
cargo run -p h264 --bin split -- test-data/test.h264
```

## License

MIT, see [LICENSE](LICENSE).
