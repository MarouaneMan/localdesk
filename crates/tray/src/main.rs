//! `localdesk-tray`: LocalDesk in the top bar. Starts and stops `localdesk`, shows its state
//! in the icon (color + viewer count) and menu, and its log and connections in a window.
//!
//! Threads: GTK on the main thread (the window); a small tokio runtime for the tray
//! (D-Bus), the child process and the status socket. They share `hub::Hub`.
//!
//! `localdesk-tray --start` also starts the server right away. Launching it again while it
//! runs opens the window of the running one (GTK's single-instance application).

mod demo;
mod desktop;
mod hub;
mod icon;
mod startup;
mod supervisor;
mod tray;
mod window;

use std::cell::{Cell, OnceCell};
use std::rc::Rc;
use std::sync::Arc;

use gtk::glib;
use gtk::prelude::*;
use gtk4 as gtk;
use ksni::TrayMethods;
use tokio::sync::mpsc;

use crate::hub::{Hub, UiEvent};
use crate::supervisor::Cmd;

fn main() -> glib::ExitCode {
    let mut start_now = false;
    let mut screenshot: Option<std::path::PathBuf> = None;
    let mut args = std::env::args().skip(1);
    while let Some(arg) = args.next() {
        match arg.as_str() {
            "--start" => start_now = true,
            // Docs only: the window with made-up data, rendered to a PNG (see demo.rs).
            "--screenshot" => match args.next() {
                Some(p) => screenshot = Some(p.into()),
                None => {
                    eprintln!("--screenshot needs a file name");
                    return glib::ExitCode::FAILURE;
                }
            },
            "-h" | "--help" => {
                println!("localdesk-tray [--start]\n\nLocalDesk in the top bar. --start: start the server right away.");
                return glib::ExitCode::SUCCESS;
            }
            other => {
                eprintln!("unknown argument {other:?} (try --help)");
                return glib::ExitCode::FAILURE;
            }
        }
    }

    if let Some(out) = screenshot {
        // Its own app id and no D-Bus uniqueness: works while the real tray runs.
        let app = gtk::Application::builder()
            .application_id(format!("{}.Screenshot", desktop::APP_ID))
            .flags(gtk::gio::ApplicationFlags::NON_UNIQUE)
            .build();
        app.connect_activate(move |app| {
            let (tx, _rx) = async_channel::unbounded();
            demo::screenshot(app, Arc::new(Hub::new(tx)), out.clone());
        });
        return app.run_with_args::<&str>(&[]);
    }

    let app = gtk::Application::builder().application_id(desktop::APP_ID).build();
    let first = Rc::new(Cell::new(true));
    let show: Rc<OnceCell<async_channel::Sender<UiEvent>>> = Rc::new(OnceCell::new());

    app.connect_startup({
        let show = show.clone();
        move |app| startup(app, start_now, &show)
    });
    // The first activation is our own start; later ones are the user launching us again.
    app.connect_activate(move |_| {
        if !first.replace(false)
            && let Some(tx) = show.get()
        {
            let _ = tx.send_blocking(UiEvent::Show(None));
        }
    });
    // GTK must not see our arguments.
    app.run_with_args::<&str>(&[])
}

fn startup(app: &gtk::Application, start_now: bool, show: &OnceCell<async_channel::Sender<UiEvent>>) {
    // No window most of the time: keep running anyway.
    std::mem::forget(app.hold());
    if let Err(e) = desktop::install_app_entry() {
        eprintln!("localdesk-tray: writing the app entry: {e}");
    }

    let (ui_tx, ui_rx) = async_channel::unbounded();
    let _ = show.set(ui_tx.clone());
    let hub = Arc::new(Hub::new(ui_tx));
    let (cmd_tx, cmd_rx) = mpsc::unbounded_channel();

    let rt = Box::leak(Box::new(
        tokio::runtime::Builder::new_multi_thread().worker_threads(2).thread_name("tray-rt").enable_all().build().expect("tokio runtime"),
    ));
    rt.spawn(supervisor::run(hub.clone(), cmd_rx));
    rt.spawn({
        let hub = hub.clone();
        let cmds = cmd_tx.clone();
        async move {
            match (tray::Tray { hub: hub.clone(), cmds }).spawn().await {
                Ok(handle) => {
                    let _ = hub.tray.set(handle);
                }
                Err(e) => {
                    hub.note(format!("no tray icon ({e}); is the AppIndicator extension on?"));
                    hub.send(UiEvent::Show(None));
                }
            }
        }
    });
    if start_now {
        let _ = cmd_tx.send(Cmd::Start);
    }

    let app = app.clone();
    glib::spawn_future_local(async move {
        let window: OnceCell<Rc<window::Window>> = OnceCell::new();
        while let Ok(ev) = ui_rx.recv().await {
            match ev {
                UiEvent::Changed => {
                    if let Some(w) = window.get() {
                        w.refresh();
                    }
                }
                UiEvent::Log(line) => {
                    if let Some(w) = window.get() {
                        w.append(&line);
                    }
                }
                UiEvent::Show(token) => {
                    window.get_or_init(|| window::Window::new(&app, hub.clone(), cmd_tx.clone())).present(token.as_deref())
                }
                UiEvent::Quit => app.quit(),
            }
        }
    });
}
