//! What `localdesk` tells local tools (the tray) about itself, over a Unix socket at
//! [`socket_path`], readable only by the user.
//!
//! The server writes a [`Snapshot`] as one JSON line when a client connects, then another
//! each time something changes (a client connects or leaves, the TV stream starts or stops).
//! A client may write the line `stop` to shut the server down cleanly (like Ctrl+C).

use std::path::PathBuf;

use serde::{Deserialize, Serialize};

/// Bumped when a field changes meaning; fields are only added otherwise.
pub const VERSION: u32 = 1;

#[derive(Debug, Clone, Default, PartialEq, Serialize, Deserialize)]
pub struct Snapshot {
    pub version: u32,
    pub pid: u32,
    /// Unix seconds.
    pub started: u64,
    /// The web page, when served (`--web-port`).
    pub page: Option<String>,
    /// The TV channel list (`tv.m3u`), when the TV stream is on (`--hls-port`).
    pub tv: Option<String>,
    /// The TV stream's encoder is running (someone watched in the last 30 s).
    pub tv_running: bool,
    pub sessions: Vec<SessionInfo>,
    pub tv_viewers: Vec<TvViewer>,
}

/// A browser (phone) streaming the screen.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct SessionInfo {
    pub id: u64,
    /// IP address.
    pub remote: String,
    /// "WebSocket" or "WebTransport".
    pub transport: String,
    /// Unix seconds.
    pub since: u64,
}

/// A player that fetched the TV playlist or a segment in the last 30 s.
#[derive(Debug, Clone, PartialEq, Serialize, Deserialize)]
pub struct TvViewer {
    pub ip: String,
    /// Unix seconds.
    pub since: u64,
}

/// `$XDG_RUNTIME_DIR/localdesk.sock`, or `/tmp/localdesk-<uid>.sock` without a runtime dir.
pub fn socket_path() -> PathBuf {
    match std::env::var_os("XDG_RUNTIME_DIR").filter(|d| !d.is_empty()) {
        Some(dir) => PathBuf::from(dir).join("localdesk.sock"),
        None => {
            let uid = std::fs::metadata("/proc/self").map(|m| std::os::unix::fs::MetadataExt::uid(&m)).unwrap_or(0);
            PathBuf::from(format!("/tmp/localdesk-{uid}.sock"))
        }
    }
}

/// Unix seconds now.
pub fn now() -> u64 {
    std::time::SystemTime::now().duration_since(std::time::UNIX_EPOCH).map_or(0, |d| d.as_secs())
}
