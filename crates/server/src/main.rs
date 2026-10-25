mod clock;
mod fake_source;

use std::path::PathBuf;

use clap::Parser;
use tracing::info;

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
}

#[tokio::main]
async fn main() -> anyhow::Result<()> {
    tracing_subscriber::fmt()
        .with_env_filter(
            tracing_subscriber::EnvFilter::try_from_default_env().unwrap_or_else(|_| "info".into()),
        )
        .init();

    let args = Args::parse();
    let server = transport::Server::bind(args.port, &args.cert, &args.key).await?;

    loop {
        let pending = server.accept().await;
        let fps = args.fps;
        tokio::spawn(async move {
            let session = match pending.establish().await {
                Ok(s) => s,
                Err(e) => return info!("handshake failed: {e}"),
            };
            let remote = session.remote();
            let result = fake_source::stream(&session, fps).await;
            info!(%remote, "session ended: {}", result.err().map_or("ok".into(), |e| e.to_string()));
        });
    }
}
