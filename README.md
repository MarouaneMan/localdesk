# screenshare

Rust streaming server + browser client over WebTransport.

```
crates/proto       wire format (frame header, control messages), shared with web/src/protocol.ts
crates/transport   WebTransport server: one uni stream per frame, control stream from the client
crates/server      the binary: CLI, frame sources (H.264 file loop or fake frames), send loop
crates/h264        Annex B splitter
crates/capture     screen capture: GNOME portal + PipeWire DMA-BUFs → frames in CUDA (not wired to the server yet)
crates/gpu         C library (EGL, GL, CUDA driver API) behind a small Rust wrapper
web/               Vite + TypeScript client: jitter buffer → WebCodecs decoder → canvas
certs/             local CA + server cert for 192.168.1.11 (scripts/make-cert.sh <ip>)
```

## Install

```sh
sudo apt install libpipewire-0.3-dev libspa-0.2-dev clang libclang-dev pkg-config libegl-dev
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
cd web && npm install && npm run dev   # page on https://192.168.1.11:8443
```

Open `https://192.168.1.11:8443` on a device that trusts `certs/ca.crt`.
The page reloads by itself when a file in `web/` changes, and reconnects when the server restarts.
The `stats` button toggles the stats panel.

Server options:

```sh
cargo run -p server -- --source fake                        # undecodable fake frames (transport only)
cargo run -p server -- --file other.h264                    # Annex B with AUDs; every IDR needs its SPS/PPS
cargo run -p server -- --chaos-delay-ms 30 --chaos-every 10 # write every 10th frame 30 ms late
```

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
`~/.local/state/screenshare/restore_token`, so later runs start without it (delete the file to
pick again). `grab` prints the negotiated format and DMA-BUF modifier, then fps and frame
intervals per second. GNOME only sends a frame when the screen changes, so move the mouse.
`--png` copies one frame to the CPU (debug only).

How a frame gets into CUDA (`crates/gpu/csrc/gpu.c`): GNOME's DMA-BUF is imported as an
EGLImage and bound to a GL texture. CUDA refuses to register that texture (and the EGLImage),
so a GL copy (`glCopyImageSubData`) moves it into one of 3 GL-allocated textures that CUDA
registered once. Readers lock the newest slot and read it as a `CUarray` (BGRx bytes).

## Tools

```sh
cargo test                                            # protocol tests
cd web && npm test                                    # jitter buffer tests
cargo run -p transport --example probe -- [url] [secs]   # command-line client, checks frames, requests one keyframe
cargo run -p h264 --bin split -- test-data/test.h264
```
