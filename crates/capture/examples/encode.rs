//! Captures the screen, encodes each frame with NVENC and writes the H.264 stream to a file.
//!
//! cargo run -p capture --example encode -- [--seconds 10] [--out screen.h264] [--png small.png]
//!     [--size 1920x1080|native] [--bitrate 16000000] [--verbose]
//!
//! Prints once per second: fps, encode time (avg/max), bytes per frame, bitrate and keyframes.
//! Frames are encoded when GNOME sends them (move the mouse). `--png` saves the scaled frame
//! encoded at ~1 s (CPU copy, debug only) and prints its index in the stream, to compare colors.

use std::io::Write;
use std::path::PathBuf;
use std::time::{Duration, Instant};

use anyhow::{Context, Result};
use capture::{Capture, Frame, Options};
use clap::Parser;
use gpu::{Encoder, EncoderConfig};

#[derive(Parser)]
struct Args {
    #[arg(long, default_value_t = 10)]
    seconds: u64,
    #[arg(long, default_value = "screen.h264")]
    out: PathBuf,
    /// Save one scaled frame as PNG.
    #[arg(long)]
    png: Option<PathBuf>,
    /// Output size, or "native" for no scaling.
    #[arg(long, default_value = "1920x1080")]
    size: capture::Size,
    /// CBR bitrate in bit/s.
    #[arg(long, default_value_t = 16_000_000)]
    bitrate: u32,
    #[arg(long)]
    verbose: bool,
}

#[derive(Default)]
struct Window {
    frames: u32,
    keyframes: u32,
    bytes: u64,
    max_bytes: usize,
    enc_sum: f64,
    enc_max: f64,
}

impl Window {
    fn add(&mut self, size: usize, keyframe: bool, encode_ms: f64) {
        self.frames += 1;
        self.keyframes += keyframe as u32;
        self.bytes += size as u64;
        self.max_bytes = self.max_bytes.max(size);
        self.enc_sum += encode_ms;
        self.enc_max = self.enc_max.max(encode_ms);
    }

    fn print(&self, label: &str, secs: f64) {
        let n = self.frames.max(1) as f64;
        println!(
            "{label}: {:5.1} fps | encode {:4.2} avg / {:5.2} max ms | {:6.0} avg / {:6} max B/frame | {:6.2} Mbit/s | {} key",
            self.frames as f64 / secs,
            self.enc_sum / n,
            self.enc_max,
            self.bytes as f64 / n,
            self.max_bytes,
            self.bytes as f64 * 8.0 / secs / 1e6,
            self.keyframes,
        );
    }
}

#[tokio::main]
async fn main() -> Result<()> {
    let args = Args::parse();
    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_default_env().unwrap_or_else(|_| "info".into()),
        )
        .init();

    let capture = Capture::start(Options {
        verbose: args.verbose,
        size: args.size,
        input: false,
    })
    .await?;
    let result = run(&capture, &args).await;
    capture.stop().await?;
    println!("stopped");
    result
}

async fn run(capture: &Capture, args: &Args) -> Result<()> {
    let mut encoder = Encoder::new(capture.gpu(), EncoderConfig::LowLatency { bitrate: args.bitrate }, Duration::from_secs(10));
    let mut out = std::io::BufWriter::new(
        std::fs::File::create(&args.out).with_context(|| format!("create {}", args.out.display()))?,
    );
    let mut frames = capture.frames();
    let deadline = tokio::time::sleep(Duration::from_secs(args.seconds));
    tokio::pin!(deadline);
    let ctrl_c = tokio::signal::ctrl_c();
    tokio::pin!(ctrl_c);

    let start = Instant::now();
    let mut total = Window::default();
    let mut window = Window::default();
    let mut window_start = Instant::now();
    let mut png = args.png.clone();
    let mut index = 0u64;

    loop {
        tokio::select! {
            _ = &mut deadline => break,
            _ = &mut ctrl_c => { println!("ctrl+c"); break }
            r = frames.changed() => {
                if r.is_err() {
                    println!("capture thread stopped");
                    break;
                }
            }
        }
        frames.borrow_and_update();
        let Some(frame) = capture.gpu().lock_latest() else {
            continue;
        };
        let packet = encoder.encode(&frame, false)?;
        if start.elapsed() >= Duration::from_secs(1)
            && let Some(path) = png.take()
        {
            save_png(&frame, &path)?;
            println!("png: stream frame #{index} (0-based)");
        }
        drop(frame);
        out.write_all(&packet.data)?;
        index += 1;

        window.add(packet.data.len(), packet.keyframe, packet.encode_ms);
        total.add(packet.data.len(), packet.keyframe, packet.encode_ms);
        if window_start.elapsed() >= Duration::from_secs(1) {
            window.print("1s", window_start.elapsed().as_secs_f64());
            window = Window::default();
            window_start = Instant::now();
        }
    }
    out.flush()?;
    total.print("total", start.elapsed().as_secs_f64());
    println!(
        "wrote {} ({index} frames), CUarray re-registrations: {}",
        args.out.display(),
        encoder.reregistrations()
    );
    Ok(())
}

/// Debug only: CPU copy of a frame. The slot holds R, G, B, x bytes.
fn save_png(frame: &Frame, path: &PathBuf) -> Result<()> {
    let (w, h) = (frame.width(), frame.height());
    let bgrx = frame.download()?;
    let rgb: Vec<u8> = bgrx
        .as_chunks::<4>()
        .0
        .iter()
        .flat_map(|p| [p[0], p[1], p[2]])
        .collect();
    let file = std::io::BufWriter::new(std::fs::File::create(path)?);
    let mut enc = png::Encoder::new(file, w, h);
    enc.set_color(png::ColorType::Rgb);
    enc.set_depth(png::BitDepth::Eight);
    enc.write_header()?.write_image_data(&rgb)?;
    println!("png: wrote {} ({w}x{h})", path.display());
    Ok(())
}
