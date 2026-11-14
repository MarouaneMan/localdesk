//! Live status for local tools (the tray): who's connected, whether the TV stream runs, on a
//! Unix socket (see `proto::status`). Also takes `stop` from there.

use std::net::IpAddr;
use std::os::unix::fs::PermissionsExt;
use std::path::PathBuf;
use std::sync::Arc;
use std::sync::atomic::{AtomicU64, Ordering};
use std::time::{Duration, Instant};

use anyhow::Context;
use proto::status::{SessionInfo, Snapshot, TvViewer, VERSION, now};
use tokio::io::{AsyncBufReadExt, AsyncWriteExt, BufReader};
use tokio::net::{UnixListener, UnixStream};
use tokio::sync::{Notify, watch};
use tracing::{debug, info, warn};

#[derive(Clone)]
pub struct Status {
    inner: Arc<Inner>,
}

struct Inner {
    snapshot: watch::Sender<Snapshot>,
    next_id: AtomicU64,
    /// When each TV viewer was last seen (kept here, not in the snapshot, so a request every
    /// 2 s doesn't wake every status client).
    tv_seen: std::sync::Mutex<Vec<(IpAddr, Instant)>>,
    /// Notified when a client asks the server to stop.
    stop: Notify,
}

impl Status {
    pub fn new(page: Option<String>, tv: Option<String>) -> Self {
        let snapshot = Snapshot { version: VERSION, pid: std::process::id(), started: now(), page, tv, ..Default::default() };
        Self {
            inner: Arc::new(Inner {
                snapshot: watch::Sender::new(snapshot),
                next_id: AtomicU64::new(1),
                tv_seen: Default::default(),
                stop: Notify::new(),
            }),
        }
    }

    pub fn set_tv(&self, tv: Option<String>) {
        self.inner.snapshot.send_modify(|s| s.tv = tv);
    }

    /// A phone session; it's listed until the guard drops.
    pub fn session(&self, remote: IpAddr, transport: &str) -> SessionGuard {
        let id = self.inner.next_id.fetch_add(1, Ordering::Relaxed);
        let info = SessionInfo { id, remote: remote.to_canonical().to_string(), transport: transport.into(), since: now() };
        self.inner.snapshot.send_modify(|s| s.sessions.push(info));
        SessionGuard { status: self.clone(), id }
    }

    /// A TV player fetched the playlist or a segment.
    pub fn tv_request(&self, ip: IpAddr) {
        let ip = ip.to_canonical();
        let mut seen = self.inner.tv_seen.lock().unwrap();
        if let Some(entry) = seen.iter_mut().find(|(i, _)| *i == ip) {
            entry.1 = Instant::now();
            return;
        }
        seen.push((ip, Instant::now()));
        drop(seen);
        self.inner.snapshot.send_modify(|s| s.tv_viewers.push(TvViewer { ip: ip.to_string(), since: now() }));
    }

    /// Forgets TV viewers not seen for `idle`.
    pub fn tv_prune(&self, idle: Duration) {
        let mut seen = self.inner.tv_seen.lock().unwrap();
        let before = seen.len();
        seen.retain(|(_, t)| t.elapsed() < idle);
        if seen.len() == before {
            return;
        }
        let keep: Vec<String> = seen.iter().map(|(ip, _)| ip.to_string()).collect();
        drop(seen);
        self.inner.snapshot.send_modify(|s| s.tv_viewers.retain(|v| keep.contains(&v.ip)));
    }

    pub fn set_tv_running(&self, running: bool) {
        self.inner.snapshot.send_if_modified(|s| std::mem::replace(&mut s.tv_running, running) != running);
    }

    /// Resolves when a status client sent `stop`.
    pub async fn stop_requested(&self) {
        self.inner.stop.notified().await
    }

    /// Listens on `path` (0600) until the task is dropped. A stale socket file from a crashed
    /// run is replaced; one that answers means another `localdesk` runs, which is an error.
    pub async fn bind(&self, path: PathBuf) -> anyhow::Result<impl Future<Output = ()> + use<>> {
        if path.exists() {
            if UnixStream::connect(&path).await.is_ok() {
                anyhow::bail!("another localdesk is running ({} answers)", path.display());
            }
            let _ = std::fs::remove_file(&path);
        }
        let listener = UnixListener::bind(&path).with_context(|| format!("binding {}", path.display()))?;
        std::fs::set_permissions(&path, std::fs::Permissions::from_mode(0o600))?;
        let status = self.clone();
        Ok(async move {
            let _cleanup = RemoveOnDrop(path);
            loop {
                match listener.accept().await {
                    Ok((sock, _)) => {
                        let status = status.clone();
                        tokio::spawn(async move {
                            if let Err(e) = status.client(sock).await {
                                debug!("status client: {e:#}");
                            }
                        });
                    }
                    Err(e) => {
                        warn!("status socket: accept: {e}");
                        tokio::time::sleep(Duration::from_secs(1)).await;
                    }
                }
            }
        })
    }

    async fn client(&self, sock: UnixStream) -> anyhow::Result<()> {
        let (r, mut w) = sock.into_split();
        // Commands are read on their own: a client may write `stop` and hang up at once, and
        // then our first snapshot write fails; the command must still be seen.
        let status = self.clone();
        tokio::spawn(async move {
            let mut lines = BufReader::new(r).lines();
            while let Ok(Some(cmd)) = lines.next_line().await {
                match cmd.trim() {
                    "stop" => {
                        info!("stop requested over the status socket");
                        status.inner.stop.notify_one();
                    }
                    other => debug!("status client: unknown command {other:?}"),
                }
            }
        });
        let mut rx = self.inner.snapshot.subscribe();
        loop {
            let mut line = serde_json::to_vec(&*rx.borrow_and_update())?;
            line.push(b'\n');
            w.write_all(&line).await?;
            rx.changed().await?;
        }
    }
}

pub struct SessionGuard {
    status: Status,
    id: u64,
}

impl Drop for SessionGuard {
    fn drop(&mut self) {
        let id = self.id;
        self.status.inner.snapshot.send_modify(|s| s.sessions.retain(|x| x.id != id));
    }
}

struct RemoveOnDrop(PathBuf);

impl Drop for RemoveOnDrop {
    fn drop(&mut self) {
        let _ = std::fs::remove_file(&self.0);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[tokio::test]
    async fn clients_get_snapshots_and_can_stop_the_server() {
        let dir = std::env::temp_dir().join(format!("localdesk-status-test-{}", std::process::id()));
        std::fs::create_dir_all(&dir).unwrap();
        let path = dir.join("s.sock");
        let status = Status::new(Some("https://x:8443".into()), None);
        let server = tokio::spawn(status.bind(path.clone()).await.unwrap());

        let sock = UnixStream::connect(&path).await.unwrap();
        let (r, mut w) = sock.into_split();
        let mut lines = BufReader::new(r).lines();
        let first: Snapshot = serde_json::from_str(&lines.next_line().await.unwrap().unwrap()).unwrap();
        assert_eq!(first.page.as_deref(), Some("https://x:8443"));
        assert!(first.sessions.is_empty());

        let guard = status.session("::ffff:192.168.1.20".parse().unwrap(), "WebSocket");
        let s: Snapshot = serde_json::from_str(&lines.next_line().await.unwrap().unwrap()).unwrap();
        assert_eq!(s.sessions.len(), 1);
        assert_eq!(s.sessions[0].remote, "192.168.1.20");
        drop(guard);
        let s: Snapshot = serde_json::from_str(&lines.next_line().await.unwrap().unwrap()).unwrap();
        assert!(s.sessions.is_empty());

        // Repeated requests from one viewer: one change only.
        status.tv_request("192.168.1.30".parse().unwrap());
        status.tv_request("192.168.1.30".parse().unwrap());
        let s: Snapshot = serde_json::from_str(&lines.next_line().await.unwrap().unwrap()).unwrap();
        assert_eq!(s.tv_viewers.len(), 1);
        status.tv_prune(Duration::ZERO);
        let s: Snapshot = serde_json::from_str(&lines.next_line().await.unwrap().unwrap()).unwrap();
        assert!(s.tv_viewers.is_empty());

        // A second server on the same path refuses to start.
        assert!(Status::new(None, None).bind(path.clone()).await.is_err());

        w.write_all(b"stop\n").await.unwrap();
        tokio::time::timeout(Duration::from_secs(2), status.stop_requested()).await.unwrap();

        // Write `stop` and hang up right away (what a script does; the snapshot write to it
        // fails): still a stop.
        {
            let mut s = UnixStream::connect(&path).await.unwrap();
            s.write_all(b"stop\n").await.unwrap();
        }
        tokio::time::timeout(Duration::from_secs(2), status.stop_requested()).await.expect("stop after hang-up");
        server.abort();
        let _ = server.await;
        assert!(!path.exists(), "socket removed when the server task ends");
        let _ = std::fs::remove_dir_all(&dir);
    }
}
