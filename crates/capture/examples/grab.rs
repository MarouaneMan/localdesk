//! Captures the screen into CUDA and prints what arrives.
//!
//! cargo run -p capture --example grab -- [--seconds 5] [--png shot.png] [--size 1920x1080|native] [--verbose]
//!
//! Prints the negotiated format and modifier, then once per second: fps and average/max frame
//! interval. `--png` copies one frame back to the CPU (debug only) after the first second.
//! GNOME sends frames only when the screen changes, so move the mouse.

use std::path::PathBuf;
use std::time::{Duration, Instant};

use anyhow::{Context, Result};
use capture::{Capture, Options};
use clap::Parser;

#[derive(Parser)]
struct Args {
    #[arg(long, default_value_t = 5)]
    seconds: u64,
    /// Save one frame as PNG.
    #[arg(long)]
    png: Option<PathBuf>,
    /// EGL/CUDA details and negotiation steps.
    #[arg(long)]
    verbose: bool,
    /// Output size, or "native" for no scaling.
    #[arg(long, default_value = "1920x1080")]
    size: capture::Size,
}

#[derive(Default)]
struct Window {
    frames: u32,
    interval_sum: f64,
    interval_max: f64,
}

impl Window {
    fn add(&mut self, interval_ms: Option<f64>) {
        self.frames += 1;
        if let Some(i) = interval_ms {
            self.interval_sum += i;
            self.interval_max = self.interval_max.max(i);
        }
    }

    fn print(&self, label: &str, secs: f64) {
        println!(
            "{label}: {:5.1} fps | interval {:5.1} avg / {:5.1} max ms",
            self.frames as f64 / secs,
            self.interval_sum / self.frames.max(1) as f64,
            self.interval_max,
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
    let cpu_start = cpu_seconds();
    let start = Instant::now();
    let result = run(&capture, &args).await;
    let wall = start.elapsed().as_secs_f64();
    if let (Some(a), Some(b)) = (cpu_start, cpu_seconds()) {
        println!(
            "cpu: {:.1}% of one core over {wall:.1} s",
            (b - a) / wall * 100.0
        );
    }
    capture.stop().await?;
    println!("stopped");
    result
}

async fn run(capture: &Capture, args: &Args) -> Result<()> {
    let mut frames = capture.frames();
    let mut format = capture.format();
    let deadline = tokio::time::sleep(Duration::from_secs(args.seconds));
    tokio::pin!(deadline);
    let ctrl_c = tokio::signal::ctrl_c();
    tokio::pin!(ctrl_c);

    let start = Instant::now();
    let mut total = Window::default();
    let mut window = Window::default();
    let mut window_start = Instant::now();
    let mut last: Option<Instant> = None;
    let mut png = args.png.clone();
    let mut printed_format = false;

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
        if !printed_format && let Some(f) = format.borrow_and_update().clone() {
            println!(
                "format: {} {}x{}, DMA-BUF modifier {:#018x}, GNOME max {:.2} fps",
                f.format, f.width, f.height, f.modifier, f.max_fps
            );
            printed_format = true;
        }
        let Some(info) = *frames.borrow_and_update() else {
            continue;
        };

        let interval = last.map(|t| (info.captured_at - t).as_secs_f64() * 1e3);
        last = Some(info.captured_at);
        window.add(interval);
        total.add(interval);

        if window_start.elapsed() >= Duration::from_secs(1) {
            window.print("1s", window_start.elapsed().as_secs_f64());
            window = Window::default();
            window_start = Instant::now();
        }

        if start.elapsed() >= Duration::from_secs(1)
            && let Some(path) = png.take()
        {
            save_png(capture, &path)?;
        }
    }
    total.print("total", start.elapsed().as_secs_f64());
    if let Some(path) = png {
        println!(
            "no PNG: no frame after the first second ({} not written)",
            path.display()
        );
    }
    Ok(())
}

/// Debug only: CPU copy of the newest frame. The slot holds R, G, B, x bytes.
fn save_png(capture: &Capture, path: &PathBuf) -> Result<()> {
    let frame = capture.gpu().lock_latest().context("no frame to save")?;
    let (w, h) = (frame.width(), frame.height());
    let bgrx = frame.download()?;
    drop(frame);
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

/// User + system CPU time of this process, from /proc/self/stat (clock ticks of 1/100 s).
fn cpu_seconds() -> Option<f64> {
    let stat = std::fs::read_to_string("/proc/self/stat").ok()?;
    // Fields after the command name, which is in parentheses and may contain spaces.
    let rest = &stat[stat.rfind(')')? + 2..];
    let f: Vec<&str> = rest.split_whitespace().collect();
    let utime: f64 = f.get(11)?.parse().ok()?;
    let stime: f64 = f.get(12)?.parse().ok()?;
    Some((utime + stime) / 100.0)
}
