mod clock;
mod fake_source;
mod hls;
mod power;
mod file_source;
mod screen_source;
mod source;
mod status;
mod web;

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
#[command(about = "LocalDesk streaming server")]
struct Args {
    /// UDP port for WebTransport.
    #[arg(long, default_value_t = 4433)]
    port: u16,
    /// TCP port for the web page (HTTPS); 0 to not serve it (e.g. using `npm run dev`).
    #[arg(long, default_value_t = 8443)]
    web_port: u16,
    /// Server certificate (PEM), made by scripts/make-cert.sh.
    #[arg(long, default_value_os_t = config_dir().join("server.crt"))]
    cert: PathBuf,
    #[arg(long, default_value_os_t = config_dir().join("server.key"))]
    key: PathBuf,
    /// Frames per second for the file and fake sources (the screen sends at its own rate).
    #[arg(long, default_value_t = 60)]
    fps: u32,
    #[arg(long, value_enum, default_value_t = SourceKind::Screen)]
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
    /// TCP port for the TV stream (HLS over plain HTTP, with audio); 0 to turn it off.
    /// Needs `--source screen`.
    #[arg(long, default_value_t = 8080)]
    hls_port: u16,
    /// TV stream frame rate (50 suits 50 fps broadcasts).
    #[arg(long, default_value_t = 60)]
    hls_fps: u32,
    /// TV stream quality target: NVENC constant quality, 1-51, lower is better.
    #[arg(long, default_value_t = 23)]
    hls_cq: u32,
    /// TV stream bitrate cap in bit/s.
    #[arg(long, default_value_t = 10_000_000)]
    hls_max_bitrate: u32,
    /// TV stream AAC bitrate in bit/s.
    #[arg(long, default_value_t = 160_000)]
    hls_audio_bitrate: u32,
    /// Testing: write every --chaos-every'th frame this many ms late.
    #[arg(long, default_value_t = 0)]
    chaos_delay_ms: u64,
    #[arg(long, default_value_t = 0)]
    chaos_every: u32,
}

/// `$XDG_CONFIG_HOME/localdesk` (default `~/.config/localdesk`): certificates.
fn config_dir() -> PathBuf {
    std::env::var_os("XDG_CONFIG_HOME")
        .filter(|d| !d.is_empty())
        .map(PathBuf::from)
        .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".config")))
        .unwrap_or_default()
        .join("localdesk")
}

fn hls_encoder(args: &Args) -> gpu::EncoderConfig {
    gpu::EncoderConfig::Quality { cq: args.hls_cq, max_bitrate: args.hls_max_bitrate, fps: args.hls_fps }
}

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_default_env().unwrap_or_else(|_| "info,zbus=error".into()),
        )
        .init();

    let args = Args::parse();
    if args.fps == 0 {
        anyhow::bail!("--fps must be at least 1");
    }
    if !(1..=240).contains(&args.hls_fps) {
        anyhow::bail!("--hls-fps must be 1 to 240");
    }
    if !(1..=51).contains(&args.hls_cq) {
        anyhow::bail!("--hls-cq must be 1 to 51");
    }
    for path in [&args.cert, &args.key] {
        if !path.exists() {
            anyhow::bail!(
                "{} not found: run make-cert.sh once (/usr/share/localdesk/make-cert.sh when installed from the .deb, scripts/make-cert.sh in the repo), or pass --cert/--key",
                path.display()
            );
        }
    }
    // First, so a second instance fails before the screen-share dialog.
    let page = (args.web_port != 0).then(|| format!("https://{}:{}", web::local_name(), args.web_port));
    let status = status::Status::new(page, None);
    tokio::spawn(status.bind(proto::status::socket_path()).await?);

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
            let check = gpu::Encoder::check(capture.gpu(), gpu::EncoderConfig::LowLatency { bitrate: args.bitrate })
                .and_then(|()| match args.hls_port {
                    0 => Ok(()),
                    _ => gpu::Encoder::check(capture.gpu(), hls_encoder(&args)),
                });
            if let Err(e) = check {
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
    if args.web_port != 0 {
        let tls = transport::tls::acceptor(&args.cert, &args.key)?;
        let page = web::WebServer::bind(args.web_port, tls).await?;
        tokio::spawn(page.run());
        info!("open https://{}:{}", web::local_name(), args.web_port);
    }

    let tv = match (&capture, args.hls_port) {
        (_, 0) => None,
        (None, _) => {
            info!("TV stream off: it needs --source screen");
            None
        }
        (Some(capture), port) => {
            let tv = hls::Hls::new(
                capture.gpu().clone(),
                status.clone(),
                hls::Config {
                    port,
                    fps: args.hls_fps,
                    cq: args.hls_cq,
                    max_bitrate: args.hls_max_bitrate,
                    audio_bitrate: args.hls_audio_bitrate,
                },
            );
            tokio::spawn(tv.clone().bind().await?);
            info!("TV: {} (starts when a player opens it)", tv.url());
            status.set_tv(Some(tv.url()));
            Some(tv)
        }
    };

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
            _ = status.stop_requested() => {
                info!("shutting down (asked over the status socket)");
                break;
            }
        };
        let opts = opts.clone();
        let fps = args.fps;
        let clip = clip.clone();
        let screen = capture.as_ref().map(|c| (c.gpu().clone(), c.frames()));
        let bitrate = args.bitrate;
        let status = status.clone();
        sessions.spawn(async move {
            let session = match pending.establish().await {
                Ok(s) => s,
                Err(e) => return info!("handshake failed: {e}"),
            };
            let remote = session.remote();
            info!(%remote, transport = session.kind(), "session started");
            let _listed = status.session(remote.ip(), session.kind());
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

    // Stop the TV stream and the capture first (removes GNOME's sharing indicator), then end
    // the sessions, which closes their encoders.
    if let Some(tv) = &tv {
        tv.shutdown().await;
    }
    if let Some(capture) = capture {
        capture.stop().await?;
        info!("screen capture stopped");
    }
    sessions.shutdown().await;
    Ok(())
}
