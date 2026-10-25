//! GNOME portal session: one monitor, cursor embedded, restore token on disk.
//!
//! With input (the default for the server), the session is a RemoteDesktop session that
//! also carries the screen cast, so GNOME asks once for both and [`Input`] can click.
//! Without input it's a plain ScreenCast session. The two keep separate restore tokens.

use std::os::fd::OwnedFd;
use std::path::PathBuf;
use std::sync::Arc;

use anyhow::{Result, anyhow, bail};
use ashpd::desktop::remote_desktop::{DeviceType, KeyState, RemoteDesktop, SelectDevicesOptions};
use ashpd::desktop::screencast::{CursorMode, Screencast, SelectSourcesOptions, SourceType, Stream};
use ashpd::desktop::{PersistMode, Session};
use ashpd::enumflags2::BitFlags;
use tokio::sync::mpsc;
use tracing::{info, warn};

pub struct Portal {
    screencast: Screencast,
    kind: Kind,
    pub node_id: u32,
}

enum Kind {
    View(Session<Screencast>),
    Remote(Arc<Remote>, Input),
}

struct Remote {
    proxy: RemoteDesktop,
    session: Session<RemoteDesktop>,
    node_id: u32,
    /// Stream size in the compositor's (logical) pixels: the space of absolute motion.
    size: (f64, f64),
}

/// Mouse button for [`Input::click`].
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum Button {
    Left,
    Right,
}

enum Event {
    Move(f64, f64),
    Click(Button, f64, f64),
}

/// Pointer input into the shared monitor. Cheap to clone. Events go to one worker task
/// that applies them in order; of several queued moves only the newest is applied.
#[derive(Clone)]
pub struct Input(mpsc::UnboundedSender<Event>);

impl Input {
    fn spawn(remote: Arc<Remote>) -> Self {
        let (tx, mut rx) = mpsc::unbounded_channel();
        tokio::spawn(async move {
            let mut next = None;
            loop {
                let mut ev = match next.take() {
                    Some(ev) => ev,
                    None => match rx.recv().await {
                        Some(ev) => ev,
                        None => return, // every Input dropped
                    },
                };
                // Skip to the newest move; keep whatever came after it for the next round.
                while let Event::Move(..) = ev {
                    match rx.try_recv() {
                        Ok(e @ Event::Move(..)) => ev = e,
                        Ok(e) => {
                            next = Some(e);
                            break;
                        }
                        Err(_) => break,
                    }
                }
                if let Err(e) = remote.apply(ev).await {
                    warn!("pointer input failed: {e}");
                }
            }
        });
        Input(tx)
    }

    /// Moves the pointer to (`x`, `y`) of the monitor, each from 0 to 1.
    pub fn move_to(&self, x: f64, y: f64) {
        let _ = self.0.send(Event::Move(x, y));
    }

    /// Moves the pointer to (`x`, `y`) and clicks.
    pub fn click(&self, button: Button, x: f64, y: f64) {
        let _ = self.0.send(Event::Click(button, x, y));
    }
}

impl Remote {
    async fn apply(&self, ev: Event) -> ashpd::Result<()> {
        let (Event::Move(x, y) | Event::Click(_, x, y)) = ev;
        let (x, y) = (x.clamp(0.0, 1.0) * self.size.0, y.clamp(0.0, 1.0) * self.size.1);
        self.proxy
            .notify_pointer_motion_absolute(&self.session, self.node_id, x, y, Default::default())
            .await?;
        if let Event::Click(button, ..) = ev {
            // Linux input event codes: BTN_LEFT, BTN_RIGHT.
            let code = match button {
                Button::Left => 0x110,
                Button::Right => 0x111,
            };
            let p = &self.proxy;
            p.notify_pointer_button(&self.session, code, KeyState::Pressed, Default::default()).await?;
            p.notify_pointer_button(&self.session, code, KeyState::Released, Default::default()).await?;
        }
        Ok(())
    }
}

impl Portal {
    /// `input`: also ask for pointer control (RemoteDesktop portal).
    pub async fn open(input: bool) -> Result<Self> {
        if input {
            Self::open_remote().await
        } else {
            Self::open_view().await
        }
    }

    fn sources() -> SelectSourcesOptions {
        SelectSourcesOptions::default()
            .set_cursor_mode(CursorMode::Embedded)
            .set_sources(BitFlags::from(SourceType::Monitor))
            .set_multiple(false)
    }

    async fn open_view() -> Result<Self> {
        let token_path = token_path("restore_token")?;
        let old_token = std::fs::read_to_string(&token_path).ok();
        let screencast = Screencast::new().await?;
        let session = screencast.create_session(Default::default()).await?;
        screencast
            .select_sources(
                &session,
                Self::sources()
                    .set_persist_mode(PersistMode::ExplicitlyRevoked)
                    .set_restore_token(old_token.as_deref()),
            )
            .await?
            .response()?;
        let streams = screencast.start(&session, None, Default::default()).await?.response()?;
        save_new_token(&token_path, streams.restore_token());
        let stream = first_stream(streams.streams())?;
        let node_id = stream.pipe_wire_node_id();
        info!(node_id, size = ?stream.size(), restored = old_token.is_some(), "screencast started (view only)");
        Ok(Self { screencast, kind: Kind::View(session), node_id })
    }

    async fn open_remote() -> Result<Self> {
        let token_path = token_path("restore_token_remote")?;
        let old_token = std::fs::read_to_string(&token_path).ok();
        let proxy = RemoteDesktop::new().await?;
        let screencast = Screencast::new().await?;
        let session = proxy.create_session(Default::default()).await?;
        // Persistence belongs to the RemoteDesktop side; the screen cast must not ask for it.
        proxy
            .select_devices(
                &session,
                SelectDevicesOptions::default()
                    .set_devices(BitFlags::from(DeviceType::Pointer))
                    .set_persist_mode(PersistMode::ExplicitlyRevoked)
                    .set_restore_token(old_token.as_deref()),
            )
            .await?
            .response()?;
        screencast.select_sources(&session, Self::sources()).await?.response()?;
        let started = proxy.start(&session, None, Default::default()).await?.response()?;
        save_new_token(&token_path, started.restore_token());

        let stream = first_stream(started.streams())?;
        let node_id = stream.pipe_wire_node_id();
        let Some((w, h)) = stream.size() else {
            let _ = session.close().await;
            bail!("portal gave no stream size; can't map clicks");
        };
        let pointer = started.devices().contains(DeviceType::Pointer);
        if !pointer {
            warn!("pointer control was not granted: clicks will be ignored");
        }
        info!(node_id, size = ?(w, h), restored = old_token.is_some(), pointer, "screencast started (with input)");
        let remote = Arc::new(Remote { proxy, session, node_id, size: (w as f64, h as f64) });
        let input = Input::spawn(remote.clone());
        Ok(Self { screencast, kind: Kind::Remote(remote, input), node_id })
    }

    /// Pointer input, if this is a RemoteDesktop session.
    pub fn input(&self) -> Option<Input> {
        match &self.kind {
            Kind::Remote(_, input) => Some(input.clone()),
            Kind::View(_) => None,
        }
    }

    pub async fn pipewire_fd(&self) -> Result<OwnedFd> {
        Ok(match &self.kind {
            Kind::View(s) => self.screencast.open_pipe_wire_remote(s, Default::default()).await?,
            Kind::Remote(r, _) => self.screencast.open_pipe_wire_remote(&r.session, Default::default()).await?,
        })
    }

    /// Ends the session, which removes GNOME's screen-share indicator.
    pub async fn close(&self) {
        let r = match &self.kind {
            Kind::View(s) => s.close().await,
            Kind::Remote(r, _) => r.session.close().await,
        };
        if let Err(e) = r {
            warn!("closing the portal session: {e}");
        }
    }
}

fn first_stream(streams: &[Stream]) -> Result<&Stream> {
    streams.first().ok_or_else(|| anyhow!("portal returned no stream"))
}

/// GNOME hands out a new token each time; the old one stops working.
fn save_new_token(path: &PathBuf, token: Option<&str>) {
    if let Some(token) = token
        && let Err(e) = save_token(path, token)
    {
        warn!("could not save restore token to {}: {e}", path.display());
    }
}

/// `$XDG_STATE_HOME/screenshare/<name>` (default `~/.local/state`).
fn token_path(name: &str) -> Result<PathBuf> {
    let base = match std::env::var_os("XDG_STATE_HOME") {
        Some(dir) => PathBuf::from(dir),
        None => PathBuf::from(std::env::var_os("HOME").ok_or_else(|| anyhow!("HOME not set"))?)
            .join(".local/state"),
    };
    Ok(base.join("screenshare").join(name))
}

fn save_token(path: &PathBuf, token: &str) -> std::io::Result<()> {
    std::fs::create_dir_all(path.parent().expect("token path has a parent"))?;
    std::fs::write(path, token)
}
