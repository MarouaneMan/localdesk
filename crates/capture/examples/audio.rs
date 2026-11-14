//! Captures what the PC plays (the default output's monitor) and prints, per second, the
//! samples received, chunk count and peak level.
//!
//! cargo run -p capture --example audio -- [--seconds 5]

use std::sync::mpsc;
use std::time::{Duration, Instant};

use capture::audio::{AudioCapture, CHANNELS, SAMPLE_RATE};
use clap::Parser;

#[derive(Parser)]
struct Args {
    #[arg(long, default_value_t = 5)]
    seconds: u64,
}

fn main() -> anyhow::Result<()> {
    tracing_subscriber::fmt().with_env_filter("info").init();
    let args = Args::parse();
    let (tx, rx) = mpsc::channel();
    let capture = AudioCapture::start(tx)?;
    let end = Instant::now() + Duration::from_secs(args.seconds);
    let mut window = Instant::now();
    let (mut frames, mut chunks, mut peak) = (0usize, 0usize, 0i32);
    while Instant::now() < end {
        if let Ok(chunk) = rx.recv_timeout(Duration::from_millis(100)) {
            frames += chunk.samples.len() / CHANNELS;
            chunks += 1;
            peak = chunk.samples.iter().fold(peak, |p, &s| p.max((s as i32).abs()));
        }
        if window.elapsed() >= Duration::from_secs(1) {
            println!("{frames} frames ({:.3} s of {SAMPLE_RATE} Hz) in {chunks} chunks, peak {peak}", frames as f64 / SAMPLE_RATE as f64);
            (frames, chunks, peak) = (0, 0, 0);
            window = Instant::now();
        }
    }
    capture.stop();
    Ok(())
}
