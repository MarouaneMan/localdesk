# screenshare

Rust streaming server + browser client over WebTransport.

```
crates/proto       wire format (frame header), shared with web/src/protocol.ts
crates/transport   WebTransport server: one uni stream per frame
crates/server      the binary: CLI + frame source (fake frames for now)
crates/h264        Annex B splitter (for later)
web/               Vite + TypeScript client
certs/             local CA + server cert for 192.168.1.11 (scripts/make-cert.sh <ip>)
```

## Run

```sh
cargo run -p server                 # WebTransport on udp/4433 (run from repo root)
cd web && npm install && npm run dev   # page on https://192.168.1.11:8443
```

Open `https://192.168.1.11:8443` on a device that trusts `certs/ca.crt`.
The page reloads by itself when a file in `web/` changes, and reconnects when the server restarts.

## Tools

```sh
cargo test                                            # protocol tests
cargo run -p transport --example probe -- [url] [secs]   # command-line client, checks frames
cargo run -p h264 --bin split -- test-data/test.h264
```
