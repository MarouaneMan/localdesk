//! Command-line test client: connects like the web page does, reads frames
//! for a few seconds and prints what arrived. Skips certificate checks.
//! Usage: cargo run -p transport --example probe -- [url] [seconds]

use std::{
    sync::{Arc, Mutex},
    time::{Duration, Instant},
};

use proto::{FrameHeader, HEADER_LEN};
use tokio::io::AsyncReadExt;
use wtransport::{ClientConfig, Endpoint};

#[derive(Default)]
struct Totals {
    frames: u64,
    bytes: u64,
    keyframes: u64,
    out_of_order: u64,
    corrupt: u64,
    max_seq: Option<u32>,
}

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    let mut args = std::env::args().skip(1);
    let url = args.next().unwrap_or("https://127.0.0.1:4433/".into());
    let secs: u64 = args.next().map_or(Ok(5), |s| s.parse())?;

    let config = ClientConfig::builder().with_bind_default().with_no_cert_validation().build();
    let conn = Endpoint::client(config)?.connect(&url).await?;
    println!("connected to {url}, reading for {secs}s");

    let totals = Arc::new(Mutex::new(Totals::default()));
    let start = Instant::now();
    let deadline = start + Duration::from_secs(secs);
    while let Ok(stream) = tokio::time::timeout_at(deadline.into(), conn.accept_uni()).await {
        let mut stream = stream?;
        let totals = totals.clone();
        tokio::spawn(async move {
            let mut buf = Vec::new();
            if stream.read_to_end(&mut buf).await.is_err() {
                return;
            }
            let Ok(h) = FrameHeader::decode(&buf) else { return };
            let payload = &buf[HEADER_LEN..];
            let ok = payload.len() == h.payload_len as usize
                && payload.iter().enumerate().all(|(i, &b)| b == h.seq.wrapping_add(i as u32) as u8);
            let mut t = totals.lock().unwrap();
            t.frames += 1;
            t.bytes += buf.len() as u64;
            t.keyframes += h.keyframe as u64;
            t.corrupt += !ok as u64;
            match t.max_seq {
                Some(m) if h.seq < m => t.out_of_order += 1,
                _ => t.max_seq = Some(h.seq),
            }
        });
    }

    let t = totals.lock().unwrap();
    let el = start.elapsed().as_secs_f64();
    println!(
        "{} frames ({:.1} fps), {:.1} Mbit/s, {} keyframes, {} out of order, {} corrupt, last seq {:?}",
        t.frames,
        t.frames as f64 / el,
        t.bytes as f64 * 8.0 / 1e6 / el,
        t.keyframes,
        t.out_of_order,
        t.corrupt,
        t.max_seq
    );
    Ok(())
}
