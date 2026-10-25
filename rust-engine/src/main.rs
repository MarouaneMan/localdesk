use std::{sync::Arc, time::Duration};
use rust_engine::h264;
use wtransport::{endpoint::IncomingSession, Endpoint, Identity, ServerConfig};

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    tracing_subscriber::fmt()
        .with_env_filter(tracing_subscriber::EnvFilter::from_default_env())
        .init();

    let frames = Arc::new(h264::split_frames(&std::fs::read("test.h264")?));
    println!("loaded {} frames", frames.len());

    let id = Identity::load_pemfiles("certs/server.crt", "certs/server.key").await?;
    let cfg = ServerConfig::builder()
        .with_bind_default(4433)
        .with_identity(id)
        .build();
    let server = Endpoint::server(cfg)?;
    println!("WebTransport on udp/4433");

    loop {
        let incoming = server.accept().await;
        let frames = frames.clone();
        tokio::spawn(async move {
            if let Err(e) = session(incoming, frames).await {
                println!("session ended: {e}");
            }
        });
    }
}

async fn session(incoming: IncomingSession, frames: Arc<Vec<h264::Frame>>) -> anyhow::Result<()> {
    let conn = incoming.await?.accept().await?;
    println!("client connected");

    let mut tick = tokio::time::interval(Duration::from_micros(1_000_000 / 60));

    let mut n: u64 = 0;
    loop {

        if n < 5 || n % 60 == 0 { println!("frame {n} stream opened"); }

        tick.tick().await;
        let idx = (n as usize) % frames.len(); // the clip starts with a keyframe, so each loop does too
        let pts_us = n * 1_000_000 / 60;

        let mut hdr = [0u8; 9];
        hdr[0] = frames[idx].key as u8;
        hdr[1..].copy_from_slice(&pts_us.to_be_bytes());

        // Open the stream here, in order. Write it in a separate task,
        // so a slow frame doesn't delay the next tick.
        let mut s = conn.open_uni().await?.await?;
        let frames = frames.clone();
        tokio::spawn(async move {
            let _ = s.write_all(&hdr).await;
            let _ = s.write_all(&frames[idx].data).await;
            let _ = s.finish().await;
        });

        n += 1;
        if n % 600 == 0 {
            println!("sent {n} frames");
        }
    }
}
