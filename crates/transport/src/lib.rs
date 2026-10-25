//! WebTransport server: accepts browser sessions and sends frames to them,
//! one unidirectional stream per frame.
//!
//! Streams are opened in frame order and each one is written in its own task.
//! Older frames get higher stream priority, so when bandwidth is short quinn
//! sends bytes in frame order (a big keyframe goes out before the small frames
//! after it, which can't be decoded without it anyway). A lost packet still
//! only delays its own frame, so the client may sometimes get frames out of
//! order and has to sort that out.
//!
//! The client sends control messages (keyframe requests) on one bidirectional
//! stream that it opens; see [`Session::accept_control`].

use std::{
    path::Path,
    time::{Duration, Instant},
};

use anyhow::Context;
use bytes::Bytes;
use proto::{ControlMsg, FrameHeader};
use tokio::sync::mpsc;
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

    /// Waits for the client's control stream in the background and forwards its
    /// messages. The receiver ends when the stream or the connection closes.
    /// (QUIC only announces a stream once data is sent on it, so nothing shows
    /// up here until the client's first message.)
    pub fn accept_control(&self) -> mpsc::UnboundedReceiver<ControlMsg> {
        let (tx, rx) = mpsc::unbounded_channel();
        let conn = self.conn.clone();
        tokio::spawn(async move {
            let result = async {
                let (_send, mut recv) = conn.accept_bi().await?;
                debug!(remote = %conn.remote_address(), "control stream open");
                let mut buf = Vec::new();
                let mut chunk = [0u8; 256];
                while let Some(n) = recv.read(&mut chunk).await? {
                    buf.extend_from_slice(&chunk[..n]);
                    while let Some((msg, used)) = ControlMsg::decode(&buf)? {
                        buf.drain(..used);
                        if tx.send(msg).is_err() {
                            return Ok(()); // session ended
                        }
                    }
                }
                anyhow::Ok(())
            }
            .await;
            if let Err(e) = result {
                debug!("control stream ended: {e}");
            }
        });
        rx
    }

    /// Opens a new stream for this frame and writes it in the background.
    /// Returns once the stream is open (so frames keep their order), not when it's sent.
    /// `hold` delays the write (for testing late frames); use `Duration::ZERO` normally.
    /// Fails when the connection is gone.
    pub async fn send_frame(&self, header: FrameHeader, payload: Bytes, hold: Duration) -> anyhow::Result<()> {
        debug_assert_eq!(header.payload_len as usize, payload.len());
        let start = Instant::now();
        let mut stream = self.conn.open_uni().await?.await?;
        // Lower seq = higher priority (quinn sends higher first). Wraps after ~1 year at 60 fps.
        stream.set_priority(-((header.seq & 0x7fff_ffff) as i32));
        let waited = start.elapsed();
        if waited > SLOW_OPEN {
            warn!(seq = header.seq, remote = %self.remote(), "waited {waited:?} for the client to accept a new stream");
        }
        tokio::spawn(async move {
            if !hold.is_zero() {
                tokio::time::sleep(hold).await;
            }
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
