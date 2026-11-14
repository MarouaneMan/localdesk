//! Serves the web client over HTTPS (TCP `--web-port`), so one command runs everything.
//!
//! The files are built and embedded by build.rs. Minimal HTTP/1.1: GET and HEAD, keep-alive,
//! and single byte ranges (Safari fetches `<video>` sources with `Range` and won't play
//! them without a 206).

use std::net::SocketAddr;
use std::time::Duration;

use anyhow::Context;
use tokio::io::{AsyncBufReadExt, AsyncRead, AsyncWrite, AsyncWriteExt, BufReader};
use tokio::net::{TcpListener, TcpStream};
use tracing::{debug, info, warn};
use transport::tls::TlsAcceptor;

include!(concat!(env!("OUT_DIR"), "/web_assets.rs"));

const HANDSHAKE_TIMEOUT: Duration = Duration::from_secs(10);
/// A keep-alive connection with no new request for this long is closed.
const IDLE_TIMEOUT: Duration = Duration::from_secs(30);
/// Request line + headers larger than this are refused.
const MAX_HEAD: usize = 16 * 1024;

pub struct WebServer {
    tcp: TcpListener,
    tls: TlsAcceptor,
}

impl WebServer {
    pub async fn bind(port: u16, tls: TlsAcceptor) -> anyhow::Result<Self> {
        let tcp = TcpListener::bind(("::", port)).await.with_context(|| format!("binding tcp/{port} for the web page"))?;
        Ok(WebServer { tcp, tls })
    }

    /// Accepts connections forever, one task each.
    pub async fn run(self) {
        loop {
            match self.tcp.accept().await {
                Ok((sock, addr)) => {
                    let tls = self.tls.clone();
                    tokio::spawn(async move {
                        if let Err(e) = connection(sock, addr, tls).await {
                            debug!(remote = %addr, "web: {e:#}");
                        }
                    });
                }
                Err(e) => warn!("web: tcp accept: {e}"),
            }
        }
    }
}

async fn connection(sock: TcpStream, addr: SocketAddr, tls: TlsAcceptor) -> anyhow::Result<()> {
    // A client that rejects our certificate does so after the server's side of the TLS 1.3
    // handshake is done, so it shows up as the first read failing.
    let untrusted = |e: &dyn std::fmt::Display| {
        info!(remote = %addr, "web: client dropped the TLS connection ({e}); does it trust ca.crt from ~/.config/localdesk, and did it open the page by name, not IP?");
    };
    let stream = match tokio::time::timeout(HANDSHAKE_TIMEOUT, tls.accept(sock)).await {
        Ok(Ok(s)) => s,
        Ok(Err(e)) => {
            untrusted(&e);
            return Ok(());
        }
        Err(_) => return Ok(()),
    };
    let (r, mut w) = tokio::io::split(stream);
    let mut r = BufReader::new(r);
    let mut first = true;
    loop {
        let req = match tokio::time::timeout(IDLE_TIMEOUT, read_request(&mut r)).await {
            Err(_) => return Ok(()), // idle keep-alive
            Ok(Err(e)) if first && e.downcast_ref::<std::io::Error>().is_some() => {
                untrusted(&e);
                return Ok(());
            }
            Ok(req) => req?,
        };
        first = false;
        let Some(req) = req else { return Ok(()) }; // client closed
        respond(&mut w, &req).await?;
        debug!(remote = %addr, method = req.method, path = req.path, "web request");
    }
}

#[derive(Debug, Default, PartialEq)]
pub struct Request {
    pub method: String,
    pub path: String,
    pub range: Option<String>,
    pub host: Option<String>,
}

impl Request {
    /// The path without query or fragment.
    pub fn file(&self) -> &str {
        self.path.split(['?', '#']).next().unwrap_or("/")
    }
}

/// Reads one request head; `None` if the connection closed before one started.
pub async fn read_request<R: AsyncRead + Unpin>(r: &mut BufReader<R>) -> anyhow::Result<Option<Request>> {
    let mut line = String::new();
    let mut total = 0;
    let mut req = Request::default();
    loop {
        line.clear();
        let n = r.read_line(&mut line).await?;
        total += n;
        if total > MAX_HEAD {
            anyhow::bail!("request head too large");
        }
        if n == 0 {
            if req.method.is_empty() {
                return Ok(None);
            }
            anyhow::bail!("connection closed mid-request");
        }
        let text = line.trim_end_matches(['\r', '\n']);
        if req.method.is_empty() {
            let mut parts = text.split(' ');
            req.method = parts.next().unwrap_or_default().to_owned();
            req.path = parts.next().context("request line without a path")?.to_owned();
        } else if text.is_empty() {
            return Ok(Some(req));
        } else if let Some((name, value)) = text.split_once(':') {
            if name.eq_ignore_ascii_case("range") {
                req.range = Some(value.trim().to_owned());
            } else if name.eq_ignore_ascii_case("host") {
                req.host = Some(value.trim().to_owned());
            }
        }
    }
}

async fn respond<W: AsyncWrite + Unpin>(w: &mut W, req: &Request) -> anyhow::Result<()> {
    if req.method != "GET" && req.method != "HEAD" {
        return simple(w, "405 Method Not Allowed", "Allow: GET, HEAD\r\n").await;
    }
    let path = req.file();
    let path = if path == "/" { "/index.html" } else { path };
    let Some(&(_, body)) = ASSETS.iter().find(|(p, _)| *p == path) else {
        return simple(w, "404 Not Found", "").await;
    };
    // Vite puts a content hash in every file name under /assets/, so those never change.
    let cache = if path.starts_with("/assets/") { "public, max-age=31536000, immutable" } else { "no-cache" };
    send(w, req, content_type(path), cache, "", body).await
}

/// Answers a GET or HEAD with `body` (or the part of it a `Range` asks for). `extra` is more
/// header lines, each ending in \r\n.
pub async fn send<W: AsyncWrite + Unpin>(
    w: &mut W,
    req: &Request,
    content_type: &str,
    cache: &str,
    extra: &str,
    body: &[u8],
) -> anyhow::Result<()> {
    let len = body.len();
    let (status, part, range) = match req.range.as_deref().map(|r| parse_range(r, len)) {
        None => ("200 OK", body, String::new()),
        Some(Some((start, end))) => {
            ("206 Partial Content", &body[start..=end], format!("Content-Range: bytes {start}-{end}/{len}\r\n"))
        }
        Some(None) => return simple(w, "416 Range Not Satisfiable", &format!("Content-Range: bytes */{len}\r\n")).await,
    };
    let head = format!(
        "HTTP/1.1 {status}\r\nContent-Type: {content_type}\r\nContent-Length: {}\r\nAccept-Ranges: bytes\r\nCache-Control: {cache}\r\n{range}{extra}\r\n",
        part.len(),
    );
    w.write_all(head.as_bytes()).await?;
    if req.method == "GET" {
        w.write_all(part).await?;
    }
    w.flush().await?;
    Ok(())
}

pub async fn simple<W: AsyncWrite + Unpin>(w: &mut W, status: &str, extra: &str) -> anyhow::Result<()> {
    let head = format!("HTTP/1.1 {status}\r\nContent-Length: 0\r\n{extra}\r\n");
    w.write_all(head.as_bytes()).await?;
    w.flush().await?;
    Ok(())
}

/// A single `bytes=` range as inclusive (start, end) within `len`; `None` if unsatisfiable
/// or not understood (multiple ranges included).
fn parse_range(value: &str, len: usize) -> Option<(usize, usize)> {
    let spec = value.strip_prefix("bytes=")?;
    if spec.contains(',') || len == 0 {
        return None;
    }
    let (start, end) = spec.split_once('-')?;
    let (start, end) = match (start.trim(), end.trim()) {
        ("", suffix) => {
            let n: usize = suffix.parse().ok()?;
            if n == 0 {
                return None;
            }
            (len.saturating_sub(n), len - 1)
        }
        (start, "") => (start.parse().ok()?, len - 1),
        (start, end) => (start.parse().ok()?, end.parse::<usize>().ok()?.min(len - 1)),
    };
    (start <= end && start < len).then_some((start, end))
}

fn content_type(path: &str) -> &'static str {
    match path.rsplit_once('.').map(|(_, ext)| ext) {
        Some("html") => "text/html; charset=utf-8",
        Some("js") => "text/javascript; charset=utf-8",
        Some("css") => "text/css; charset=utf-8",
        Some("json") | Some("map") => "application/json",
        Some("webmanifest") => "application/manifest+json",
        Some("svg") => "image/svg+xml",
        Some("png") => "image/png",
        Some("ico") => "image/x-icon",
        Some("mp4") => "video/mp4",
        Some("wasm") => "application/wasm",
        _ => "application/octet-stream",
    }
}

/// This machine's mDNS name, for the URL printed at startup.
pub fn local_name() -> String {
    std::fs::read_to_string("/proc/sys/kernel/hostname")
        .map(|h| format!("{}.local", h.trim()))
        .unwrap_or_else(|_| "<hostname>.local".into())
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn ranges() {
        assert_eq!(parse_range("bytes=0-1", 100), Some((0, 1)));
        assert_eq!(parse_range("bytes=10-", 100), Some((10, 99)));
        assert_eq!(parse_range("bytes=-10", 100), Some((90, 99)));
        assert_eq!(parse_range("bytes=50-1000", 100), Some((50, 99)));
        assert_eq!(parse_range("bytes=100-", 100), None);
        assert_eq!(parse_range("bytes=5-2", 100), None);
        assert_eq!(parse_range("bytes=0-1,5-6", 100), None);
        assert_eq!(parse_range("items=0-1", 100), None);
    }

    #[tokio::test]
    async fn request_parsing_and_responses() {
        let raw = b"GET /?x=1 HTTP/1.1\r\nHost: a\r\nRANGE: bytes=0-1\r\n\r\nGET /nope HTTP/1.1\r\n\r\n";
        let mut r = BufReader::new(&raw[..]);
        let req = read_request(&mut r).await.unwrap().unwrap();
        assert_eq!(
            req,
            Request { method: "GET".into(), path: "/?x=1".into(), range: Some("bytes=0-1".into()), host: Some("a".into()) }
        );

        let mut out = Vec::new();
        respond(&mut out, &req).await.unwrap();
        let text = String::from_utf8_lossy(&out);
        assert!(text.starts_with("HTTP/1.1 206 Partial Content\r\n"), "{text}");
        assert!(text.contains("Content-Type: text/html"), "{text}");
        assert!(text.ends_with("\r\n\r\n<!"), "{text}");

        let req = read_request(&mut r).await.unwrap().unwrap();
        let mut out = Vec::new();
        respond(&mut out, &req).await.unwrap();
        assert!(out.starts_with(b"HTTP/1.1 404"));
        assert!(read_request(&mut r).await.unwrap().is_none());
    }
}
