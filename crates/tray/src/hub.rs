//! State shared by the tray menu, the window and the background tasks, and the plumbing
//! that tells the first two when it changes.
//!
//! The background tasks (tokio) are the only writers; the GTK thread and the tray read it.

use std::collections::VecDeque;
use std::fs::File;
use std::io::Write;
use std::path::PathBuf;
use std::sync::{Mutex, OnceLock};

use proto::status::Snapshot;

use crate::icon;

/// Log lines kept in memory for the window.
const LOG_LINES: usize = 5000;

#[derive(Debug, Clone, PartialEq, Eq)]
pub enum Run {
    Stopped,
    /// Our child runs but hasn't answered on the status socket yet (e.g. GNOME's share
    /// dialog is up).
    Starting,
    /// The status socket answers. `ours`: we started it (its logs are ours).
    Running { ours: bool },
    Stopping,
    /// Our child exited on its own with an error.
    Failed(String),
}

pub struct Model {
    pub run: Run,
    /// The server's latest snapshot while its status socket answers.
    pub status: Option<Snapshot>,
    /// Our child's pid, if we started one that still runs.
    pub child: Option<u32>,
    pub logs: VecDeque<String>,
}

impl Model {
    pub fn phones(&self) -> usize {
        self.status.as_ref().map_or(0, |s| s.sessions.len())
    }

    pub fn tvs(&self) -> usize {
        self.status.as_ref().map_or(0, |s| s.tv_viewers.len())
    }

    /// Icon color: red failed, yellow starting/stopping, grey stopped, blue a phone is
    /// connected, orange the TV is watching, green running with nobody.
    pub fn color(&self) -> icon::Rgb {
        match self.run {
            Run::Failed(_) => icon::RED,
            Run::Starting | Run::Stopping => icon::YELLOW,
            Run::Stopped => icon::GREY,
            Run::Running { .. } if self.phones() > 0 => icon::BLUE,
            Run::Running { .. } if self.tvs() > 0 => icon::ORANGE,
            Run::Running { .. } => icon::GREEN,
        }
    }

    pub fn viewers(&self) -> u32 {
        (self.phones() + self.tvs()) as u32
    }

    /// One line for the menu, tooltip and window.
    pub fn summary(&self) -> String {
        match &self.run {
            Run::Stopped => "Stopped".into(),
            Run::Starting => "Starting… (screen-share dialog?)".into(),
            Run::Stopping => "Stopping…".into(),
            Run::Failed(why) => format!("Failed: {why}"),
            Run::Running { ours } => {
                let mut parts = Vec::new();
                match self.phones() {
                    0 => {}
                    1 => parts.push("1 phone".to_string()),
                    n => parts.push(format!("{n} phones")),
                }
                match self.tvs() {
                    0 => {}
                    1 => parts.push("1 TV".to_string()),
                    n => parts.push(format!("{n} TVs")),
                }
                let who = if parts.is_empty() { "nobody connected".to_string() } else { parts.join(", ") };
                let tail = if *ours { "" } else { " (started outside the tray)" };
                format!("Running, {who}{tail}")
            }
        }
    }

    pub fn is_up(&self) -> bool {
        matches!(self.run, Run::Starting | Run::Running { .. } | Run::Stopping)
    }
}

pub enum UiEvent {
    /// The model changed: refresh the window.
    Changed,
    Log(String),
    /// Open the window, with the XDG activation token of the click that asked for it (GNOME
    /// shows a busy cursor until a window uses it).
    Show(Option<String>),
    Quit,
}

pub struct Hub {
    pub model: Mutex<Model>,
    ui: async_channel::Sender<UiEvent>,
    pub tray: OnceLock<ksni::Handle<crate::tray::Tray>>,
    log_file: Mutex<Option<File>>,
}

impl Hub {
    pub fn new(ui: async_channel::Sender<UiEvent>) -> Self {
        Self {
            model: Mutex::new(Model { run: Run::Stopped, status: None, child: None, logs: VecDeque::new() }),
            ui,
            tray: OnceLock::new(),
            log_file: Mutex::new(None),
        }
    }

    pub fn send(&self, e: UiEvent) {
        let _ = self.ui.send_blocking(e);
    }

    /// Changes the model and refreshes the tray and the window.
    pub async fn update(&self, f: impl FnOnce(&mut Model)) {
        f(&mut self.model.lock().unwrap());
        if let Some(tray) = self.tray.get() {
            tray.update(|_| {}).await;
        }
        self.send(UiEvent::Changed);
    }

    /// A log line: to the file, the ring, the window.
    pub fn log(&self, line: String) {
        if let Some(f) = self.log_file.lock().unwrap().as_mut() {
            let _ = writeln!(f, "{line}");
        }
        {
            let mut m = self.model.lock().unwrap();
            if m.logs.len() == LOG_LINES {
                m.logs.pop_front();
            }
            m.logs.push_back(line.clone());
        }
        self.send(UiEvent::Log(line));
    }

    /// The tray's own messages, marked as such.
    pub fn note(&self, msg: impl std::fmt::Display) {
        self.log(format!("[tray] {msg}"));
    }

    /// Starts a new log file for a run, keeping the last 3 as `.1` … `.3`.
    pub fn rotate_log(&self) {
        let path = log_path();
        if let Some(dir) = path.parent() {
            let _ = std::fs::create_dir_all(dir);
        }
        for i in (1..3).rev() {
            let _ = std::fs::rename(path.with_extension(format!("log.{i}")), path.with_extension(format!("log.{}", i + 1)));
        }
        let _ = std::fs::rename(&path, path.with_extension("log.1"));
        *self.log_file.lock().unwrap() = File::create(&path).ok();
    }
}

/// `$XDG_STATE_HOME/localdesk/localdesk.log` (default `~/.local/state/...`).
pub fn log_path() -> PathBuf {
    std::env::var_os("XDG_STATE_HOME")
        .filter(|d| !d.is_empty())
        .map(PathBuf::from)
        .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(".local/state")))
        .unwrap_or_default()
        .join("localdesk/localdesk.log")
}

/// "3 min", "1 h 05", from Unix seconds `since` to now.
pub fn ago(since: u64) -> String {
    let s = proto::status::now().saturating_sub(since);
    match s {
        0..60 => format!("{s} s"),
        60..3600 => format!("{} min", s / 60),
        _ => format!("{} h {:02}", s / 3600, s / 60 % 60),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use proto::status::{SessionInfo, TvViewer};

    fn running(phones: usize, tvs: usize) -> Model {
        let s = Snapshot {
            sessions: (0..phones)
                .map(|i| SessionInfo { id: i as u64, remote: "1.2.3.4".into(), transport: "WebSocket".into(), since: 0 })
                .collect(),
            tv_viewers: (0..tvs).map(|_| TvViewer { ip: "1.2.3.5".into(), since: 0 }).collect(),
            ..Default::default()
        };
        Model { run: Run::Running { ours: true }, status: Some(s), child: Some(1), logs: VecDeque::new() }
    }

    #[test]
    fn colors_counts_and_summary() {
        assert_eq!(running(0, 0).color(), icon::GREEN);
        assert_eq!(running(0, 1).color(), icon::ORANGE);
        assert_eq!(running(1, 1).color(), icon::BLUE);
        assert_eq!(running(2, 1).viewers(), 3);
        assert_eq!(running(2, 1).summary(), "Running, 2 phones, 1 TV");
        assert_eq!(running(0, 0).summary(), "Running, nobody connected");
        let mut m = running(0, 0);
        m.run = Run::Failed("exit code 1".into());
        assert_eq!(m.color(), icon::RED);
        assert!(!m.is_up());
    }
}
