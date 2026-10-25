//! WebTransport server: accepts browser sessions and sends frames to them,
//! one unidirectional stream per frame.
//!
//! Streams are opened in frame order, but each one is written in its own task,
//! so a large frame (keyframe) doesn't hold back the frames after it. The client
//! may therefore receive frames out of order and has to sort that out.

use std::{
    path::Path,
    time::{Duration, Instant},
};

use anyhow::Context;
use bytes::Bytes;
use proto::FrameHeader;
use tracing::{debug, info, warn};
use wtransport::{Connection, Endpoint, Identity, ServerConfig, endpoint::IncomingSession, endpoint::endpoint_side};

const IDLE_TIMEOUT: Duration = Duration::from_secs(5);
const KEEP_ALIVE: Duration = Duration::from_secs(1);
/// Opening a stream waits for the client to grant more streams. If that takes
/// longer than this, the client is falling behind and we log it.
const SLOW_OPEN: Duration = Duration::from_millis(100);

pub struct Server {
    endpoint: Endpoint<endpoint_side::Server>,
}

impl Server {
    /// Listens on UDP `port` (IPv4 and IPv6) with the given PEM certificate and key.
    pub async fn bind(port: u16, cert: &Path, key: &Path) -> anyhow::Result<Self> {
        let identity = Identity::load_pemfiles(cert, key)
            .await
            .with_context(|| format!("loading {} / {}", cert.display(), key.display()))?;
        let config = ServerConfig::builder()
            .with_bind_default(port)
            .with_identity(identity)
            // Drop clients that vanish without closing (iPhone locked, Wi-Fi gone)
            // after 5s instead of quinn's default 30s. Keep-alives stop a healthy
            // but quiet connection from hitting that timeout.
            .max_idle_timeout(Some(IDLE_TIMEOUT))?
            .keep_alive_interval(Some(KEEP_ALIVE))
            .build();
        let endpoint = Endpoint::server(config).with_context(|| format!("binding udp/{port}"))?;
        info!("WebTransport listening on udp/{port}");
        Ok(Server { endpoint })
    }

    /// Waits for the next client. Finish the handshake with [`Pending::establish`],
    /// ideally in a spawned task so one slow client doesn't block the others.
    pub async fn accept(&self) -> Pending {
        Pending(self.endpoint.accept().await)
    }
}

pub struct Pending(IncomingSession);

impl Pending {
    pub async fn establish(self) -> anyhow::Result<Session> {
        let request = self.0.await?;
        info!(authority = request.authority(), path = request.path(), "session request");
        let conn = request.accept().await?;
        info!(remote = %conn.remote_address(), "client connected");
        Ok(Session { conn })
    }
}

pub struct Session {
    conn: Connection,
}

impl Session {
    pub fn remote(&self) -> std::net::SocketAddr {
        self.conn.remote_address()
    }

    /// Opens a new stream for this frame and writes it in the background.
    /// Returns once the stream is open (so frames keep their order), not when it's sent.
    /// Fails when the connection is gone.
    pub async fn send_frame(&self, header: FrameHeader, payload: Bytes) -> anyhow::Result<()> {
        debug_assert_eq!(header.payload_len as usize, payload.len());
        let start = Instant::now();
        let mut stream = self.conn.open_uni().await?.await?;
        let waited = start.elapsed();
        if waited > SLOW_OPEN {
            warn!(seq = header.seq, remote = %self.remote(), "waited {waited:?} for the client to accept a new stream");
        }
        tokio::spawn(async move {
            let result = async {
                stream.write_all(&header.encode()).await?;
                stream.write_all(&payload).await?;
                stream.finish().await?;
                anyhow::Ok(())
            }
            .await;
            if let Err(e) = result {
                debug!(seq = header.seq, "frame not delivered: {e}");
            }
        });
        Ok(())
    }
}
