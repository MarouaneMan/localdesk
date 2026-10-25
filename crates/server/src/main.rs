mod clock;
mod fake_source;
mod power;
mod file_source;
mod screen_source;
mod source;

use std::{path::PathBuf, sync::Arc, time::Duration};

use clap::{Parser, ValueEnum};
use tokio::task::JoinSet;
use tracing::{error, info};

use crate::{fake_source::FakeSource, file_source::FileSource, screen_source::ScreenSource, source::stream_session};

#[derive(Clone, Copy, ValueEnum)]
enum SourceKind {
    /// Synthetic frames (not decodable), for testing the transport.
    Fake,
    /// H.264 from --file, looped.
    File,
    /// The live screen (GNOME portal + NVENC), at the rate GNOME sends frames.
    Screen,
}

#[derive(Parser, Clone)]
#[command(about = "Screenshare streaming server")]
struct Args {
    /// UDP port for WebTransport.
    #[arg(long, default_value_t = 4433)]
    port: u16,
    #[arg(long, default_value = "certs/server.crt")]
    cert: PathBuf,
    #[arg(long, default_value = "certs/server.key")]
    key: PathBuf,
    /// Frames per second for the file and fake sources (the screen sends at its own rate).
    #[arg(long, default_value_t = 60)]
    fps: u32,
    #[arg(long, value_enum, default_value_t = SourceKind::File)]
    source: SourceKind,
    /// Annex B H.264 file for `--source file`.
    #[arg(long, default_value = "test-data/test.h264")]
    file: PathBuf,
    /// `--source screen`: CBR bitrate in bit/s.
    #[arg(long, default_value_t = 16_000_000)]
    bitrate: u32,
    /// `--source screen`: frame size, or "native" for the screen's size (no scaling).
    #[arg(long, default_value = "1920x1080")]
    size: capture::Size,
    /// `--source screen`: don't ask GNOME for pointer control; clients can't click.
    #[arg(long)]
    view_only: bool,
    /// Testing: write every --chaos-every'th frame this many ms late.
    #[arg(long, default_value_t = 0)]
    chaos_delay_ms: u64,
    #[arg(long, default_value_t = 0)]
    chaos_every: u32,
}

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_default_env().unwrap_or_else(|_| "info".into()),
        )
        .init();

    let args = Args::parse();
    if args.fps == 0 {
        anyhow::bail!("--fps must be at least 1");
    }
    let clip = match args.source {
        SourceKind::File => Some(file_source::Clip::load(&args.file)?),
        _ => None,
    };
    let capture = match args.source {
        SourceKind::Screen => {
            let capture = capture::Capture::start(capture::Options {
                verbose: false,
                size: args.size,
                input: !args.view_only,
            })
            .await?;
            // Fail now, not on the first client, if NVENC can't open.
            if let Err(e) = gpu::Encoder::check(capture.gpu(), args.bitrate) {
                capture.stop().await?;
                return Err(e);
            }
            info!("screen capture started: {}, {} bit/s", args.size, args.bitrate);
            Some(capture)
        }
        _ => None,
    };
    let opts = Arc::new(source::Options {
        input: capture.as_ref().and_then(|c| c.input()),
        chaos_every: if args.chaos_delay_ms > 0 { args.chaos_every } else { 0 },
        chaos_delay: Duration::from_millis(args.chaos_delay_ms),
    });
    if opts.chaos_every > 0 {
        info!("chaos: every {}th frame written {} ms late", opts.chaos_every, args.chaos_delay_ms);
    }
    let server = transport::Server::bind(args.port, &args.cert, &args.key).await?;

    let mut sessions = JoinSet::new();
    let ctrl_c = tokio::signal::ctrl_c();
    tokio::pin!(ctrl_c);
    loop {
        let pending = tokio::select! {
            pending = server.accept() => pending,
            Some(_) = sessions.join_next() => continue, // reap finished sessions
            r = &mut ctrl_c => {
                r?;
                info!("ctrl+c: shutting down");
                break;
            }
        };
        let opts = opts.clone();
        let fps = args.fps;
        let clip = clip.clone();
        let screen = capture.as_ref().map(|c| (c.gpu().clone(), c.frames()));
        let bitrate = args.bitrate;
        sessions.spawn(async move {
            let session = match pending.establish().await {
                Ok(s) => s,
                Err(e) => return info!("handshake failed: {e}"),
            };
            let remote = session.remote();
            let result = match (clip, screen) {
                (Some(clip), _) => stream_session(&session, FileSource::new(clip, fps), &opts).await,
                (_, Some((gpu, frames))) => stream_session(&session, ScreenSource::new(gpu, frames, bitrate), &opts).await,
                _ => stream_session(&session, FakeSource::new(fps), &opts).await,
            };
            match result {
                Ok(()) => info!(%remote, "session ended"),
                Err(e) => error!(%remote, "session ended: {e:#}"),
            }
        });
    }

    // Stop the capture first (removes GNOME's sharing indicator), then end the sessions,
    // which closes their encoders.
    if let Some(capture) = capture {
        capture.stop().await?;
        info!("screen capture stopped");
    }
    sessions.shutdown().await;
    Ok(())
}
