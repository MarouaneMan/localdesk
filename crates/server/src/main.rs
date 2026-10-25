mod clock;
mod fake_source;
mod file_source;
mod source;

use std::{path::PathBuf, sync::Arc, time::Duration};

use clap::{Parser, ValueEnum};
use tracing::info;

use crate::{fake_source::FakeSource, file_source::FileSource, source::Source};

#[derive(Clone, Copy, ValueEnum)]
enum SourceKind {
    /// Synthetic frames (not decodable), for testing the transport.
    Fake,
    /// H.264 from --file, looped.
    File,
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
    /// Frames per second sent to each client.
    #[arg(long, default_value_t = 60)]
    fps: u32,
    #[arg(long, value_enum, default_value_t = SourceKind::File)]
    source: SourceKind,
    /// Annex B H.264 file for `--source file`.
    #[arg(long, default_value = "test-data/test.h264")]
    file: PathBuf,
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
    let clip = match args.source {
        SourceKind::File => Some(file_source::Clip::load(&args.file)?),
        SourceKind::Fake => None,
    };
    let opts = Arc::new(source::Options {
        fps: args.fps,
        chaos_every: if args.chaos_delay_ms > 0 { args.chaos_every } else { 0 },
        chaos_delay: Duration::from_millis(args.chaos_delay_ms),
    });
    if opts.chaos_every > 0 {
        info!("chaos: every {}th frame written {} ms late", opts.chaos_every, args.chaos_delay_ms);
    }
    let server = transport::Server::bind(args.port, &args.cert, &args.key).await?;

    loop {
        let pending = server.accept().await;
        let clip = clip.clone();
        let opts = opts.clone();
        tokio::spawn(async move {
            let session = match pending.establish().await {
                Ok(s) => s,
                Err(e) => return info!("handshake failed: {e}"),
            };
            let source: Box<dyn Source> = match clip {
                Some(clip) => Box::new(FileSource::new(clip)),
                None => Box::new(FakeSource::default()),
            };
            let remote = session.remote();
            let result = source::stream_session(&session, source, &opts).await;
            info!(%remote, "session ended: {}", result.err().map_or("ok".into(), |e| e.to_string()));
        });
    }
}
