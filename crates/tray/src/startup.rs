//! Ends GNOME's busy cursor for a tray click that opens no window.
//!
//! The AppIndicator extension hands us an XDG activation token for every click (double click,
//! each menu item) and GNOME shows a busy cursor until it's used, which normally happens when a
//! window presents it. For Start, Stop, Copy, Quit nothing does, so the cursor spins until
//! GNOME's timeout (~10 s). `gtk_shell1.set_startup_id` marks the startup done without a
//! window (what GTK 3 did). Its own short Wayland connection, separate from GTK's.

use wayland_client::protocol::wl_registry;
use wayland_client::{Connection, Dispatch, QueueHandle};

mod protocol {
    #![allow(dead_code, non_upper_case_globals, non_camel_case_types, unused_imports, clippy::all)]
    use wayland_client;
    use wayland_client::protocol::*;
    pub mod __interfaces {
        use wayland_client::backend as wayland_backend;
        use wayland_client::protocol::__interfaces::*;
        wayland_scanner::generate_interfaces!("protocols/gtk-shell.xml");
    }
    use self::__interfaces::*;
    wayland_scanner::generate_client_code!("protocols/gtk-shell.xml");
}

use protocol::gtk_shell1::GtkShell1;

#[derive(Default)]
struct State {
    shell: Option<GtkShell1>,
}

impl Dispatch<wl_registry::WlRegistry, ()> for State {
    fn event(state: &mut Self, registry: &wl_registry::WlRegistry, event: wl_registry::Event, _: &(), _: &Connection, qh: &QueueHandle<Self>) {
        if let wl_registry::Event::Global { name, interface, .. } = event
            && interface == "gtk_shell1"
        {
            state.shell = Some(registry.bind::<GtkShell1, _, _>(name, 1, qh, ()));
        }
    }
}

impl Dispatch<GtkShell1, ()> for State {
    fn event(_: &mut Self, _: &GtkShell1, _: protocol::gtk_shell1::Event, _: &(), _: &Connection, _: &QueueHandle<Self>) {}
}

/// Marks `token`'s startup complete. Errors only mean the cursor spins a while longer.
pub fn complete(token: &str) -> Result<(), String> {
    let conn = Connection::connect_to_env().map_err(|e| format!("wayland: {e}"))?;
    let mut queue = conn.new_event_queue();
    let qh = queue.handle();
    conn.display().get_registry(&qh, ());
    let mut state = State::default();
    queue.roundtrip(&mut state).map_err(|e| format!("wayland: {e}"))?;
    let shell = state.shell.as_ref().ok_or("the compositor has no gtk_shell1")?;
    shell.set_startup_id(Some(token.to_owned()));
    queue.roundtrip(&mut state).map_err(|e| format!("wayland: {e}"))?;
    Ok(())
}

/// [`complete`] in the background, if there's a token.
pub fn complete_later(token: Option<String>) {
    if let Some(t) = token {
        std::thread::spawn(move || {
            if let Err(e) = complete(&t) {
                eprintln!("localdesk-tray: ending the busy cursor: {e}");
            }
        });
    }
}

#[cfg(test)]
mod tests {
    /// Needs a Wayland session: `cargo test -p tray startup -- --ignored`. An unknown token is
    /// ignored by the compositor; this checks the request goes through without a protocol error.
    #[test]
    #[ignore]
    fn startup_complete_round_trips() {
        super::complete("localdesk-test-token").unwrap();
    }
}
