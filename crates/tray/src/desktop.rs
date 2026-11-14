//! Desktop integration: the app-grid entry, start at login, opening URLs, the clipboard.

use std::path::PathBuf;
use std::process::{Command, Stdio};

pub const APP_ID: &str = "dev.localdesk.Tray";

fn data_home() -> PathBuf {
    env_dir("XDG_DATA_HOME", ".local/share")
}

fn config_home() -> PathBuf {
    env_dir("XDG_CONFIG_HOME", ".config")
}

fn env_dir(var: &str, default: &str) -> PathBuf {
    std::env::var_os(var)
        .filter(|d| !d.is_empty())
        .map(PathBuf::from)
        .or_else(|| std::env::var_os("HOME").map(|h| PathBuf::from(h).join(default)))
        .unwrap_or_default()
}

fn autostart_path() -> PathBuf {
    config_home().join("autostart").join(format!("{APP_ID}.desktop"))
}

fn entry() -> String {
    let exe = std::env::current_exe().map_or_else(|_| "localdesk-tray".into(), |p| p.display().to_string());
    format!(
        "[Desktop Entry]\nType=Application\nName=LocalDesk\nComment=Stream this screen to the phone and the TV\n\
         Exec={exe}\nIcon=video-display\nTerminal=false\nCategories=Network;RemoteAccess;\nStartupNotify=false\n"
    )
}

/// Writes (or refreshes, if the binary moved) the app-grid entry, so the tray can be found in
/// Activities.
pub fn install_app_entry() -> std::io::Result<()> {
    // Installed from the .deb: the package provides the entry already.
    if std::env::current_exe().is_ok_and(|e| e.starts_with("/usr/")) {
        if autostart_enabled() {
            std::fs::write(autostart_path(), entry())?;
        }
        return Ok(());
    }
    let dir = data_home().join("applications");
    std::fs::create_dir_all(&dir)?;
    let path = dir.join(format!("{APP_ID}.desktop"));
    let entry = entry();
    if std::fs::read_to_string(&path).ok().as_deref() != Some(entry.as_str()) {
        std::fs::write(path, entry)?;
    }
    // Keep an enabled autostart entry pointing at this binary too.
    if autostart_enabled() {
        std::fs::write(autostart_path(), self::entry())?;
    }
    Ok(())
}

pub fn autostart_enabled() -> bool {
    autostart_path().exists()
}

pub fn set_autostart(on: bool) -> std::io::Result<()> {
    let path = autostart_path();
    if on {
        std::fs::create_dir_all(path.parent().unwrap())?;
        std::fs::write(path, entry())
    } else {
        match std::fs::remove_file(path) {
            Err(e) if e.kind() != std::io::ErrorKind::NotFound => Err(e),
            _ => Ok(()),
        }
    }
}

/// Opens `url` in the default app; `token` (XDG activation) lets that app come to the front and
/// ends GNOME's busy cursor for the click.
pub fn open_url(url: &str, token: Option<String>) {
    let mut cmd = Command::new("xdg-open");
    cmd.arg(url).stdout(Stdio::null()).stderr(Stdio::null());
    if let Some(t) = token {
        cmd.env("XDG_ACTIVATION_TOKEN", t);
    }
    let _ = cmd.spawn();
}

/// Copies with `wl-copy` (Wayland: a tray menu has no focused window for GTK's clipboard).
pub fn copy(text: &str) {
    use std::io::Write;
    if let Ok(mut c) = Command::new("wl-copy").stdin(Stdio::piped()).stdout(Stdio::null()).stderr(Stdio::null()).spawn() {
        if let Some(mut stdin) = c.stdin.take() {
            let _ = stdin.write_all(text.as_bytes());
        }
        std::thread::spawn(move || c.wait());
    }
}
