//! The top-bar icon and its menu (StatusNotifierItem; GNOME shows it through the AppIndicator
//! extension).

use std::sync::Arc;

use ksni::menu::{CheckmarkItem, StandardItem};
use ksni::{Icon, MenuItem, ToolTip};
use tokio::sync::mpsc;

use crate::hub::{Hub, Run, UiEvent, ago};
use crate::supervisor::Cmd;
use crate::{desktop, icon};

pub struct Tray {
    pub hub: Arc<Hub>,
    pub cmds: mpsc::UnboundedSender<Cmd>,
}

/// The XDG activation token of the click being handled, which the window (or browser) must
/// use, or GNOME keeps a busy cursor up until it times out. Some hosts deliver it a moment
/// after the event.
fn activation_token() -> Option<String> {
    ksni::current_xdg_activation_token().or_else(|| {
        std::thread::sleep(std::time::Duration::from_millis(1));
        ksni::current_xdg_activation_token()
    })
}

fn label(text: impl Into<String>) -> MenuItem<Tray> {
    StandardItem { label: text.into(), enabled: false, ..Default::default() }.into()
}

/// A menu item that opens no window: the click's activation token is marked used right away,
/// or GNOME shows a busy cursor for ~10 s (see `startup`).
fn action(text: &str, icon: &str, enabled: bool, f: impl Fn(&mut Tray) + Send + 'static) -> MenuItem<Tray> {
    opener(text, icon, enabled, move |t, token| {
        if let Some(token) = token
            && let Err(e) = crate::startup::complete(&token)
        {
            eprintln!("localdesk-tray: ending the busy cursor: {e}");
        }
        f(t)
    })
}

/// A menu item that hands the click's activation token to whatever it opens.
fn opener(text: &str, icon: &str, enabled: bool, f: impl Fn(&mut Tray, Option<String>) + Send + 'static) -> MenuItem<Tray> {
    let activate = Box::new(move |t: &mut Tray| f(t, activation_token()));
    StandardItem { label: text.into(), icon_name: icon.into(), enabled, activate, ..Default::default() }.into()
}

impl ksni::Tray for Tray {
    fn id(&self) -> String {
        "localdesk".into()
    }

    fn title(&self) -> String {
        "LocalDesk".into()
    }

    fn icon_pixmap(&self) -> Vec<Icon> {
        let m = self.hub.model.lock().unwrap();
        icon::render_all(m.color(), m.viewers())
            .into_iter()
            .map(|p| Icon { width: p.width, height: p.height, data: p.argb })
            .collect()
    }

    fn tool_tip(&self) -> ToolTip {
        ToolTip { title: "LocalDesk".into(), description: self.hub.model.lock().unwrap().summary(), ..Default::default() }
    }

    /// Double click (GNOME's AppIndicator host): the window.
    fn activate(&mut self, _x: i32, _y: i32) {
        self.hub.send(UiEvent::Show(activation_token()));
    }

    fn menu(&self) -> Vec<MenuItem<Self>> {
        let m = self.hub.model.lock().unwrap();
        let mut items = vec![label(m.summary())];
        let (page, tv) = m.status.as_ref().map_or((None, None), |s| (s.page.clone(), s.tv.clone()));

        items.push(match m.run {
            Run::Stopped | Run::Failed(_) => {
                action("Start", "media-playback-start", true, |t| drop(t.cmds.send(Cmd::Start)))
            }
            Run::Stopping => action("Stopping…", "media-playback-stop", false, |_| {}),
            _ => action("Stop", "media-playback-stop", true, |t| drop(t.cmds.send(Cmd::Stop))),
        });

        if let Some(s) = &m.status {
            items.push(MenuItem::Separator);
            if s.sessions.is_empty() && s.tv_viewers.is_empty() {
                items.push(label("Nobody connected"));
            }
            for x in &s.sessions {
                items.push(label(format!("📱  {}  ·  {}  ·  {}", x.remote, x.transport, ago(x.since))));
            }
            for v in &s.tv_viewers {
                items.push(label(format!("📺  {}  ·  TV  ·  {}", v.ip, ago(v.since))));
            }
            if s.tv_running {
                items.push(label("TV stream encoding"));
            }
        }

        items.push(MenuItem::Separator);
        items.push(opener("Status and logs…", "utilities-terminal", true, |t, token| t.hub.send(UiEvent::Show(token))));
        items.push(opener("Open the page", "web-browser", page.is_some(), move |_, token| {
            if let Some(url) = &page {
                desktop::open_url(url, token);
            }
        }));
        items.push(action("Copy the TV link", "edit-copy", tv.is_some(), move |_| {
            if let Some(url) = &tv {
                desktop::copy(url);
            }
        }));
        items.push(MenuItem::Separator);
        items.push(
            CheckmarkItem {
                label: "Start at login".into(),
                checked: desktop::autostart_enabled(),
                activate: Box::new(|t: &mut Tray| {
                    crate::startup::complete_later(activation_token());
                    let on = !desktop::autostart_enabled();
                    match desktop::set_autostart(on) {
                        Ok(()) => t.hub.note(format!("start at login {}", if on { "on" } else { "off" })),
                        Err(e) => t.hub.note(format!("start at login: {e}")),
                    }
                }),
                ..Default::default()
            }
            .into(),
        );
        items.push(action("Quit", "application-exit", true, |t| drop(t.cmds.send(Cmd::Quit))));
        items
    }
}
