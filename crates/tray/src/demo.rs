//! `localdesk-tray --screenshot <file.png>`: renders the status window with made-up data (no
//! real names, addresses or logs) to a PNG, for the README. Regenerate docs/tray-window.png
//! with it after changing the window.

use std::path::PathBuf;
use std::rc::Rc;
use std::sync::Arc;
use std::time::Duration;

use gtk::glib;
use gtk::prelude::*;
use gtk4 as gtk;
use proto::status::{SessionInfo, Snapshot, TvViewer, now};

use crate::hub::{Hub, Run};
use crate::window::Window;

const LOG: &[&str] = &[
    "[tray] starting /usr/local/bin/localdesk",
    "2026-11-14T18:00:01.102Z  INFO capture::portal: screencast started (with input) node_id=96 size=(2560, 1440) restored=true pointer=true",
    "2026-11-14T18:00:01.391Z  INFO capture::stream: negotiated VideoFormat::BGRx 2560x1440 modifier 0x0300000000606010, max 59.95 fps",
    "2026-11-14T18:00:01.447Z  INFO localdesk: screen capture started: 1920x1080, 16000000 bit/s",
    "2026-11-14T18:00:01.448Z  INFO transport: WebTransport listening on udp/4433",
    "2026-11-14T18:00:01.448Z  INFO transport::ws: WebSocket listening on tcp/4433",
    "2026-11-14T18:00:01.448Z  INFO localdesk: open https://desk.local:8443",
    "2026-11-14T18:00:01.449Z  INFO localdesk: TV: http://desk.local:8080/tv.m3u (starts when a player opens it)",
    "2026-11-14T18:02:13.880Z  INFO localdesk: session started remote=192.168.1.20:52144 transport=\"WebSocket\"",
    "2026-11-14T18:05:40.217Z  INFO localdesk::hls: tv: stream starting",
    "2026-11-14T18:05:40.251Z  INFO capture::audio: audio: AudioFormat::S16LE 48000 Hz, 2 channels",
    "2026-11-14T18:05:50.223Z  INFO localdesk::hls: tv: 60.0 fps, 6.84 Mbit/s, encode 4.5 ms avg, 0 frame slots skipped, audio: 0 samples of silence added, 0 dropped",
    "2026-11-14T18:06:00.224Z  INFO localdesk::hls: tv: 60.0 fps, 8.91 Mbit/s, encode 4.6 ms avg, 0 frame slots skipped, audio: 0 samples of silence added, 0 dropped",
    "2026-11-14T18:06:02.513Z  WARN localdesk: client requested a keyframe remote=192.168.1.20:52144 seq=9120",
];

/// Fills the model with sample data, shows the window, renders it to `out` and quits.
pub fn screenshot(app: &gtk::Application, hub: Arc<Hub>, out: PathBuf) {
    {
        let mut m = hub.model.lock().unwrap();
        m.run = Run::Running { ours: true };
        m.child = Some(1);
        m.status = Some(Snapshot {
            page: Some("https://desk.local:8443".into()),
            tv: Some("http://desk.home:8080/tv.m3u".into()),
            tv_running: true,
            sessions: vec![SessionInfo { id: 1, remote: "192.168.1.20".into(), transport: "WebSocket".into(), since: now() - 4 * 60 }],
            tv_viewers: vec![TvViewer { ip: "192.168.1.30".into(), since: now() - 26 * 60 }],
            ..Default::default()
        });
        m.logs = LOG.iter().map(|s| s.to_string()).collect();
    }
    let (tx, _rx) = tokio::sync::mpsc::unbounded_channel();
    let win: Rc<Window> = Window::new(app, hub, tx);
    win.present(None);
    let app = app.clone();
    // Give it time to lay out and draw once.
    glib::timeout_add_local_once(Duration::from_millis(800), move || {
        match render(win.widget(), &out) {
            Ok(()) => println!("wrote {}", out.display()),
            Err(e) => eprintln!("screenshot failed: {e}"),
        }
        app.quit();
    });

    fn render(w: &gtk::ApplicationWindow, out: &std::path::Path) -> Result<(), String> {
        let (width, height) = (w.width(), w.height());
        let paintable = gtk::WidgetPaintable::new(Some(w));
        let snapshot = gtk::Snapshot::new();
        paintable.snapshot(&snapshot, width as f64, height as f64);
        let node = snapshot.to_node().ok_or("nothing drawn")?;
        let renderer = w.native().and_then(|n| n.renderer()).ok_or("no renderer")?;
        let texture = renderer.render_texture(&node, Some(&gtk::graphene::Rect::new(0.0, 0.0, width as f32, height as f32)));
        texture.save_to_png(out).map_err(|e| e.to_string())
    }
}
