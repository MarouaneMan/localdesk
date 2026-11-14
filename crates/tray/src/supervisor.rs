//! Runs `localdesk` as a child (its output goes to the log), stops it, and follows its
//! status socket. A server started elsewhere (a terminal) shows up through the socket too, and
//! can be stopped from the tray, but its logs stay in its terminal.

use std::path::PathBuf;
use std::process::Stdio;
use std::sync::Arc;
use std::time::Duration;

use proto::status::Snapshot;
use tokio::io::{AsyncBufReadExt, AsyncRead, AsyncWriteExt, BufReader};
use tokio::net::UnixStream;
use tokio::process::{Child, Command};
use tokio::sync::mpsc;

use crate::hub::{Hub, Run, UiEvent};

pub enum Cmd {
    Start,
    Stop,
    /// Stop our child (if any), then quit the tray.
    Quit,
}

/// After `stop`, the server gets this long to close its sessions and the portal before it's
/// killed.
const STOP_GRACE: Duration = Duration::from_secs(10);

/// `localdesk` next to this binary (both come from `cargo install`), else from `PATH`.
fn server_binary() -> PathBuf {
    std::env::current_exe()
        .ok()
        .and_then(|exe| exe.parent().map(|d| d.join("localdesk")))
        .filter(|p| p.exists())
        .unwrap_or_else(|| "localdesk".into())
}

pub async fn run(hub: Arc<Hub>, mut cmds: mpsc::UnboundedReceiver<Cmd>) {
    tokio::spawn(follow_status(hub.clone()));
    let mut child: Option<Child> = None;
    let mut stopping = false;
    let mut quitting = false;
    let mut kill_at: Option<tokio::time::Instant> = None;
    loop {
        tokio::select! {
            cmd = cmds.recv() => match cmd {
                None => return,
                Some(Cmd::Start) => {
                    if child.is_none() && !hub.model.lock().unwrap().is_up() {
                        child = start(&hub).await;
                        stopping = false;
                    }
                }
                Some(Cmd::Stop) => {
                    if stop(&hub, child.as_ref()).await {
                        stopping = true;
                        kill_at = Some(tokio::time::Instant::now() + STOP_GRACE);
                    }
                }
                Some(Cmd::Quit) => {
                    quitting = true;
                    if child.is_some() && stop(&hub, child.as_ref()).await {
                        stopping = true;
                        kill_at = Some(tokio::time::Instant::now() + STOP_GRACE);
                    } else {
                        hub.send(UiEvent::Quit);
                    }
                }
            },
            status = async { child.as_mut().unwrap().wait().await }, if child.is_some() => {
                child = None;
                kill_at = None;
                let run = match status {
                    Ok(s) if s.success() || stopping => {
                        hub.note(format!("localdesk exited ({s})"));
                        Run::Stopped
                    }
                    Ok(s) => {
                        hub.note(format!("localdesk failed ({s})"));
                        Run::Failed(match s.code() {
                            Some(c) => format!("exit code {c}, see the log"),
                            None => format!("{s}, see the log"),
                        })
                    }
                    Err(e) => Run::Failed(format!("waiting for localdesk: {e}")),
                };
                hub.update(|m| {
                    m.child = None;
                    m.run = run;
                }).await;
                if quitting {
                    hub.send(UiEvent::Quit);
                }
            }
            _ = tokio::time::sleep_until(kill_at.unwrap_or_else(tokio::time::Instant::now)), if kill_at.is_some() => {
                kill_at = None;
                if let Some(c) = child.as_mut() {
                    hub.note(format!("localdesk still running {} s after stop; killing it", STOP_GRACE.as_secs()));
                    let _ = c.start_kill();
                }
            }
        }
    }
}

async fn start(hub: &Arc<Hub>) -> Option<Child> {
    hub.rotate_log();
    let bin = server_binary();
    hub.note(format!("starting {}", bin.display()));
    let spawned = Command::new(&bin)
        .env("NO_COLOR", "1") // plain log lines
        .stdin(Stdio::null())
        .stdout(Stdio::piped())
        .stderr(Stdio::piped())
        .spawn();
    let mut child = match spawned {
        Ok(c) => c,
        Err(e) => {
            hub.note(format!("can't start {}: {e}", bin.display()));
            hub.update(|m| m.run = Run::Failed(format!("can't start localdesk: {e}"))).await;
            return None;
        }
    };
    if let Some(out) = child.stdout.take() {
        tokio::spawn(pipe_lines(hub.clone(), out));
    }
    if let Some(err) = child.stderr.take() {
        tokio::spawn(pipe_lines(hub.clone(), err));
    }
    let pid = child.id();
    hub.update(|m| {
        m.child = pid;
        m.run = Run::Starting;
    })
    .await;
    Some(child)
}

async fn pipe_lines(hub: Arc<Hub>, r: impl AsyncRead + Unpin) {
    let mut lines = BufReader::new(r).lines();
    while let Ok(Some(line)) = lines.next_line().await {
        hub.log(strip_ansi(&line));
    }
}

/// Asks the server to stop: over the status socket when it answers (clean: sessions and the
/// portal close), else SIGINT to our child (same path as Ctrl+C). False if nothing to stop.
async fn stop(hub: &Arc<Hub>, child: Option<&Child>) -> bool {
    let via_socket = async {
        let mut s = UnixStream::connect(proto::status::socket_path()).await?;
        s.write_all(b"stop\n").await?;
        s.flush().await?;
        // Stay connected until the server goes away (or a moment passes), instead of hanging
        // up before it read the command.
        let mut sink = Vec::new();
        let _ = tokio::time::timeout(Duration::from_secs(2), tokio::io::AsyncReadExt::read_to_end(&mut s, &mut sink)).await;
        Ok::<_, std::io::Error>(())
    };
    if via_socket.await.is_ok() {
        hub.note("asked localdesk to stop");
    } else if let Some(pid) = child.and_then(|c| c.id()) {
        hub.note("sending SIGINT to localdesk");
        unsafe { libc::kill(pid as i32, libc::SIGINT) };
    } else {
        return false;
    }
    hub.update(|m| m.run = Run::Stopping).await;
    true
}

/// Keeps a connection to the status socket, retrying every second, and mirrors the snapshots
/// into the model.
async fn follow_status(hub: Arc<Hub>) {
    loop {
        if let Ok(sock) = UnixStream::connect(proto::status::socket_path()).await {
            let mut lines = BufReader::new(sock).lines();
            while let Ok(Some(line)) = lines.next_line().await {
                let Ok(snap) = serde_json::from_str::<Snapshot>(&line) else { continue };
                hub.update(|m| {
                    let ours = m.child == Some(snap.pid);
                    if m.run != Run::Stopping {
                        m.run = Run::Running { ours };
                    }
                    m.status = Some(snap);
                })
                .await;
            }
            // Gone: our child's exit is handled by the supervisor; an outside server just
            // disappears.
            hub.update(|m| {
                m.status = None;
                if m.child.is_none() && matches!(m.run, Run::Running { .. } | Run::Stopping) {
                    m.run = Run::Stopped;
                }
            })
            .await;
        }
        tokio::time::sleep(Duration::from_secs(1)).await;
    }
}

/// Removes ANSI escape sequences (in case something prints colors despite NO_COLOR).
fn strip_ansi(s: &str) -> String {
    let mut out = String::with_capacity(s.len());
    let mut chars = s.chars().peekable();
    while let Some(c) = chars.next() {
        if c == '\x1b' {
            if chars.peek() == Some(&'[') {
                chars.next();
                for c in chars.by_ref() {
                    if c.is_ascii_alphabetic() {
                        break;
                    }
                }
            }
        } else {
            out.push(c);
        }
    }
    out
}

#[cfg(test)]
mod tests {
    #[test]
    fn strips_colors() {
        assert_eq!(super::strip_ansi("\x1b[2m2026\x1b[0m \x1b[32m INFO\x1b[0m hi"), "2026  INFO hi");
    }
}
