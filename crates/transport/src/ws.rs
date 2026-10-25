//! WebSocket over TLS (TCP), for browsers whose WebTransport can't stream for long: iOS
//! WebKit never tops up QUIC's connection flow-control credit, so a WebTransport session
//! freezes after ~16 MiB.
//!
//! Same messages as WebTransport: each frame is one binary message (20-byte header +
//! payload); the client sends control messages as binary messages. TCP keeps frames in
//! order, so the client never sees them out of order (a lost packet delays everything
//! behind it instead).

use std::net::SocketAddr;
use std::path::Path;
use std::sync::{Arc, Mutex};
use std::time::Duration;

use anyhow::Context;
use bytes::{Bytes, BytesMut};
use futures_util::{SinkExt, StreamExt};
use proto::{ControlMsg, FrameHeader};
use rustls::pki_types::pem::PemObject;
use rustls::pki_types::{CertificateDer, PrivateKeyDer};
use tokio::net::{TcpListener, TcpStream};
use tokio::sync::mpsc;
use tokio_rustls::TlsAcceptor;
use tokio_tungstenite::tungstenite::Message;
use tracing::{debug, info};

/// TLS + WebSocket handshake must finish within this.
const HANDSHAKE_TIMEOUT: Duration = Duration::from_secs(10);
/// Frames queued for the socket. When it's full the client isn't reading (or the network
/// can't keep up) and `send` waits, up to the stall limit.
const QUEUE: usize = 16;

pub(crate) struct Listener {
    tcp: TcpListener,
    tls: TlsAcceptor,
}

impl Listener {
    /// Listens on TCP `port` (IPv4 and IPv6) with the given PEM certificate and key.
    pub(crate) async fn bind(port: u16, cert: &Path, key: &Path) -> anyhow::Result<Self> {
        let certs = CertificateDer::pem_file_iter(cert)
            .and_then(|it| it.collect::<Result<Vec<_>, _>>())
            .with_context(|| format!("loading {}", cert.display()))?;
        let key = PrivateKeyDer::from_pem_file(key).with_context(|| format!("loading {}", key.display()))?;
        let provider = Arc::new(rustls::crypto::ring::default_provider());
        let mut config = rustls::ServerConfig::builder_with_provider(provider)
            .with_safe_default_protocol_versions()?
            .with_no_client_auth()
            .with_single_cert(certs, key)?;
        config.alpn_protocols = vec![b"http/1.1".to_vec()];
        let tcp = TcpListener::bind(("::", port)).await.with_context(|| format!("binding tcp/{port}"))?;
        info!("WebSocket listening on tcp/{port}");
        Ok(Listener { tcp, tls: TlsAcceptor::from(Arc::new(config)) })
    }

    pub(crate) async fn accept(&self) -> std::io::Result<(TcpStream, SocketAddr, TlsAcceptor)> {
        let (sock, addr) = self.tcp.accept().await?;
        Ok((sock, addr, self.tls.clone()))
    }
}

pub(crate) struct WsSession {
    frames: mpsc::Sender<(Duration, Message)>,
    control: Mutex<Option<mpsc::UnboundedReceiver<ControlMsg>>>,
}

/// TLS and WebSocket handshakes, then one task writes queued frames and one reads control
/// messages.
pub(crate) async fn establish(sock: TcpStream, addr: SocketAddr, tls: TlsAcceptor) -> anyhow::Result<WsSession> {
    sock.set_nodelay(true)?;
    let ws = tokio::time::timeout(HANDSHAKE_TIMEOUT, async {
        let tls = tls.accept(sock).await.context("TLS handshake")?;
        tokio_tungstenite::accept_async(tls).await.context("WebSocket handshake")
    })
    .await
    .context("handshake timed out")??;
    info!(remote = %addr, "client connected (WebSocket)");
    let (mut sink, mut stream) = ws.split();

    let (frames, mut queue) = mpsc::channel::<(Duration, Message)>(QUEUE);
    tokio::spawn(async move {
        while let Some((hold, msg)) = queue.recv().await {
            // Chaos testing: on TCP a late frame also delays the ones behind it.
            if !hold.is_zero() {
                tokio::time::sleep(hold).await;
            }
            if let Err(e) = sink.send(msg).await {
                debug!(remote = %addr, "WebSocket write failed: {e}");
                return; // dropping `queue` makes the next send_frame fail
            }
        }
        let _ = sink.close().await;
    });

    let (control_tx, control) = mpsc::unbounded_channel();
    tokio::spawn(async move {
        let mut buf = Vec::new();
        while let Some(msg) = stream.next().await {
            let data = match msg {
                Ok(Message::Binary(b)) => b,
                Ok(Message::Close(_)) => break,
                Ok(_) => continue, // pings are answered by tungstenite
                Err(e) => {
                    debug!(remote = %addr, "WebSocket read failed: {e}");
                    break;
                }
            };
            buf.extend_from_slice(&data);
            loop {
                match ControlMsg::decode(&buf) {
                    Ok(Some((msg, used))) => {
                        buf.drain(..used);
                        if control_tx.send(msg).is_err() {
                            return; // session ended
                        }
                    }
                    Ok(None) => break,
                    Err(e) => {
                        debug!(remote = %addr, "control: {e}");
                        return;
                    }
                }
            }
        }
    });

    Ok(WsSession { frames, control: Mutex::new(Some(control)) })
}

impl WsSession {
    pub(crate) fn take_control(&self) -> mpsc::UnboundedReceiver<ControlMsg> {
        self.control.lock().unwrap().take().unwrap_or_else(|| mpsc::unbounded_channel().1)
    }

    pub(crate) async fn send_frame(
        &self,
        header: FrameHeader,
        payload: Bytes,
        hold: Duration,
        stalled: Duration,
    ) -> anyhow::Result<()> {
        // One message = header + payload (copies the compressed frame once).
        let mut msg = BytesMut::with_capacity(proto::HEADER_LEN + payload.len());
        msg.extend_from_slice(&header.encode());
        msg.extend_from_slice(&payload);
        self.frames.send_timeout((hold, Message::Binary(msg.freeze())), stalled).await.map_err(|e| match e {
            mpsc::error::SendTimeoutError::Timeout(_) => {
                anyhow::anyhow!("client read nothing for {stalled:?} (seq {}, {QUEUE} frames queued)", header.seq)
            }
            mpsc::error::SendTimeoutError::Closed(_) => anyhow::anyhow!("WebSocket closed"),
        })
    }
}
