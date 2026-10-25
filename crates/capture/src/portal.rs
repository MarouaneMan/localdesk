//! GNOME ScreenCast portal: one monitor, cursor embedded, restore token on disk.

use std::os::fd::OwnedFd;
use std::path::PathBuf;

use anyhow::{Result, anyhow};
use ashpd::desktop::screencast::{CursorMode, Screencast, SelectSourcesOptions, SourceType};
use ashpd::desktop::{PersistMode, Session};
use ashpd::enumflags2::BitFlags;
use tracing::{info, warn};

pub struct Portal {
    proxy: Screencast,
    session: Session<Screencast>,
    pub node_id: u32,
}

impl Portal {
    pub async fn open() -> Result<Self> {
        let token_path = token_path()?;
        let old_token = std::fs::read_to_string(&token_path).ok();
        let proxy = Screencast::new().await?;
        let session = proxy.create_session(Default::default()).await?;
        proxy
            .select_sources(
                &session,
                SelectSourcesOptions::default()
                    .set_cursor_mode(CursorMode::Embedded)
                    .set_sources(BitFlags::from(SourceType::Monitor))
                    .set_multiple(false)
                    .set_persist_mode(PersistMode::ExplicitlyRevoked)
                    .set_restore_token(old_token.as_deref()),
            )
            .await?
            .response()?;
        let streams = proxy
            .start(&session, None, Default::default())
            .await?
            .response()?;

        // GNOME hands out a new token each time; the old one stops working.
        if let Some(token) = streams.restore_token()
            && let Err(e) = save_token(&token_path, token)
        {
            warn!(
                "could not save restore token to {}: {e}",
                token_path.display()
            );
        }
        let stream = streams
            .streams()
            .first()
            .ok_or_else(|| anyhow!("portal returned no stream"))?;
        let node_id = stream.pipe_wire_node_id();
        info!(
            node_id,
            size = ?stream.size(),
            restored = old_token.is_some(),
            "screencast started"
        );
        Ok(Self {
            proxy,
            session,
            node_id,
        })
    }

    pub async fn pipewire_fd(&self) -> Result<OwnedFd> {
        Ok(self
            .proxy
            .open_pipe_wire_remote(&self.session, Default::default())
            .await?)
    }

    /// Ends the session, which removes GNOME's screen-share indicator.
    pub async fn close(&self) {
        if let Err(e) = self.session.close().await {
            warn!("closing the portal session: {e}");
        }
    }
}

/// `$XDG_STATE_HOME/screenshare/restore_token` (default `~/.local/state`).
fn token_path() -> Result<PathBuf> {
    let base = match std::env::var_os("XDG_STATE_HOME") {
        Some(dir) => PathBuf::from(dir),
        None => PathBuf::from(std::env::var_os("HOME").ok_or_else(|| anyhow!("HOME not set"))?)
            .join(".local/state"),
    };
    Ok(base.join("screenshare/restore_token"))
}

fn save_token(path: &PathBuf, token: &str) -> std::io::Result<()> {
    std::fs::create_dir_all(path.parent().expect("token path has a parent"))?;
    std::fs::write(path, token)
}
