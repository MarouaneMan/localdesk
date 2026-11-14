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
//! The client sends control messages (keyframe requests, clicks) on one
//! bidirectional stream that it opens; see [`Session::accept_control`].
//!
//! The same port on TCP serves WebSocket over TLS (`ws.rs`), for iOS WebKit, whose
//! WebTransport freezes after ~16 MiB. [`Session`] hides which one a client uses.

pub mod tls;
mod ws;

use std::{
    net::SocketAddr,
    path::Path,
    sync::{
        Arc,
        atomic::{AtomicUsize, Ordering},
    },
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
/// A client that grants no new stream for this long has stopped reading (e.g. a locked
/// phone that still answers keep-alives): `send_frame` fails so the session ends.
const STALLED: Duration = Duration::from_secs(2);

pub struct Server {
    endpoint: Endpoint<endpoint_side::Server>,
    ws: ws::Listener,
}

impl Server {
    /// Listens on UDP `port` (WebTransport) and TCP `port` (WebSocket), IPv4 and IPv6,
    /// with the given PEM certificate and key.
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
        let ws = ws::Listener::bind(port, cert, key).await?;
        Ok(Server { endpoint, ws })
    }

    /// Waits for the next client (WebTransport or WebSocket). Finish the handshake with
    /// [`Pending::establish`], ideally in a spawned task so one slow client doesn't block
    /// the others.
    pub async fn accept(&self) -> Pending {
        loop {
            tokio::select! {
                incoming = self.endpoint.accept() => return Pending(PendingKind::Wt(Box::new(incoming))),
                r = self.ws.accept() => match r {
                    Ok((sock, addr, tls)) => return Pending(PendingKind::Ws(sock, addr, tls)),
                    Err(e) => warn!("tcp accept: {e}"),
                },
            }
        }
    }
}

pub struct Pending(PendingKind);

enum PendingKind {
    Wt(Box<IncomingSession>),
    Ws(tokio::net::TcpStream, SocketAddr, tokio_rustls::TlsAcceptor),
}

impl Pending {
    pub async fn establish(self) -> anyhow::Result<Session> {
        match self.0 {
            PendingKind::Wt(incoming) => {
                let request = (*incoming).await?;
                info!(authority = request.authority(), path = request.path(), "session request");
                let conn = request.accept().await?;
                info!(remote = %conn.remote_address(), "client connected (WebTransport)");
                Ok(Session { remote: conn.remote_address(), kind: Kind::Wt { conn, in_flight: Arc::default() } })
            }
            PendingKind::Ws(sock, addr, tls) => {
                let ws = ws::establish(sock, addr, tls).await?;
                Ok(Session { remote: addr, kind: Kind::Ws(ws) })
            }
        }
    }
}

pub struct Session {
    remote: SocketAddr,
    kind: Kind,
}

enum Kind {
    Wt {
        conn: Connection,
        /// Frame streams opened but not yet fully written and finished.
        in_flight: Arc<AtomicUsize>,
    },
    Ws(ws::WsSession),
}

impl Session {
    pub fn remote(&self) -> SocketAddr {
        self.remote
    }

    /// "WebTransport" or "WebSocket".
    pub fn kind(&self) -> &'static str {
        match self.kind {
            Kind::Wt { .. } => "WebTransport",
            Kind::Ws(_) => "WebSocket",
        }
    }

    /// Waits for the client's control stream in the background and forwards its
    /// messages. The receiver ends when the stream or the connection closes.
    /// (QUIC only announces a stream once data is sent on it, so nothing shows
    /// up here until the client's first message.)
    pub fn accept_control(&self) -> mpsc::UnboundedReceiver<ControlMsg> {
        let conn = match &self.kind {
            Kind::Wt { conn, .. } => conn.clone(),
            Kind::Ws(ws) => return ws.take_control(),
        };
        let (tx, rx) = mpsc::unbounded_channel();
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
    /// Fails when the connection is gone or the client stopped reading for [`STALLED`].
    /// (WebSocket: queues the frame as one message, in order.)
    pub async fn send_frame(&self, header: FrameHeader, payload: Bytes, hold: Duration) -> anyhow::Result<()> {
        debug_assert_eq!(header.payload_len as usize, payload.len());
        let (conn, in_flight) = match &self.kind {
            Kind::Wt { conn, in_flight } => (conn, in_flight),
            Kind::Ws(ws) => return ws.send_frame(header, payload, hold, STALLED).await,
        };
        let start = Instant::now();
        let open = async { anyhow::Ok(conn.open_uni().await?.await?) };
        let mut stream = tokio::time::timeout(STALLED, open)
            .await
            .map_err(|_| {
                anyhow::anyhow!(
                    "client accepted no new stream for {STALLED:?} (seq {}, {} frame streams still being written, rtt {:?})",
                    header.seq,
                    in_flight.load(Ordering::Relaxed),
                    conn.rtt(),
                )
            })??;
        // Lower seq = higher priority (quinn sends higher first). Wraps after ~1 year at 60 fps.
        stream.set_priority(-((header.seq & 0x7fff_ffff) as i32));
        let waited = start.elapsed();
        if waited > SLOW_OPEN {
            warn!(seq = header.seq, remote = %self.remote(), "waited {waited:?} for the client to accept a new stream");
        }
        let in_flight = in_flight.clone();
        in_flight.fetch_add(1, Ordering::Relaxed);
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
            in_flight.fetch_sub(1, Ordering::Relaxed);
            if let Err(e) = result {
                debug!(seq = header.seq, "frame not delivered: {e}");
            }
        });
        Ok(())
    }
}
