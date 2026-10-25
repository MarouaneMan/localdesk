# screenshare

Rust streaming server + browser client over WebTransport.

```
crates/proto       wire format (frame header, control messages), shared with web/src/protocol.ts
crates/transport   WebTransport server: one uni stream per frame, control stream from the client
crates/server      the binary: CLI, frame sources (H.264 file loop or fake frames), send loop
crates/h264        Annex B splitter
web/               Vite + TypeScript client: jitter buffer → WebCodecs decoder → canvas
certs/             local CA + server cert for 192.168.1.11 (scripts/make-cert.sh <ip>)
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

## Tools

```sh
cargo test                                            # protocol tests
cd web && npm test                                    # jitter buffer tests
cargo run -p transport --example probe -- [url] [secs]   # command-line client, checks frames, requests one keyframe
cargo run -p h264 --bin split -- test-data/test.h264
```
