//! "Status and logs": who's connected, the links, Start/Stop, and the live log.
//! Created on first use; closing it only hides it.

use std::rc::Rc;
use std::sync::Arc;

use gtk::prelude::*;
use gtk::{glib, pango};
use gtk4 as gtk;
use tokio::sync::mpsc;

use crate::hub::{Hub, ago, log_path};
use crate::supervisor::Cmd;
use crate::{desktop, icon};

/// Lines kept in the log view.
const VIEW_LINES: i32 = 5000;

pub struct Window {
    hub: Arc<Hub>,
    win: gtk::ApplicationWindow,
    dot: gtk::Label,
    summary: gtk::Label,
    toggle: gtk::Button,
    page: gtk::Label,
    tv: gtk::Label,
    people: gtk::ListBox,
    view: gtk::TextView,
    end: gtk::TextMark,
    scroll: gtk::ScrolledWindow,
}

fn heading(text: &str) -> gtk::Label {
    let l = gtk::Label::new(Some(text));
    l.set_xalign(0.0);
    l.add_css_class("heading");
    l
}

/// "Page  https://…  [copy]" row in `grid`.
fn link_row(grid: &gtk::Grid, row: i32, name: &str) -> gtk::Label {
    let n = gtk::Label::new(Some(name));
    n.set_xalign(0.0);
    n.add_css_class("dim-label");
    let url = gtk::Label::new(None);
    url.set_xalign(0.0);
    url.set_selectable(true);
    url.set_hexpand(true);
    url.set_ellipsize(pango::EllipsizeMode::End);
    let copy = gtk::Button::from_icon_name("edit-copy-symbolic");
    copy.set_tooltip_text(Some("Copy"));
    copy.add_css_class("flat");
    copy.connect_clicked(glib::clone!(
        #[weak]
        url,
        move |b| b.clipboard().set_text(&url.text())
    ));
    grid.attach(&n, 0, row, 1, 1);
    grid.attach(&url, 1, row, 1, 1);
    grid.attach(&copy, 2, row, 1, 1);
    url
}

impl Window {
    pub fn new(app: &gtk::Application, hub: Arc<Hub>, cmds: mpsc::UnboundedSender<Cmd>) -> Rc<Self> {
        let win = gtk::ApplicationWindow::builder().application(app).title("LocalDesk").default_width(920).default_height(640).build();
        let root = gtk::Box::new(gtk::Orientation::Vertical, 12);
        root.set_margin_top(16);
        root.set_margin_bottom(16);
        root.set_margin_start(16);
        root.set_margin_end(16);

        // Status line: ● Running, 1 phone   [Open page] [Stop]
        let top = gtk::Box::new(gtk::Orientation::Horizontal, 10);
        let dot = gtk::Label::new(None);
        let summary = gtk::Label::new(None);
        summary.set_xalign(0.0);
        summary.set_hexpand(true);
        summary.add_css_class("title-3");
        summary.set_ellipsize(pango::EllipsizeMode::End);
        let open = gtk::Button::with_label("Open the page");
        let toggle = gtk::Button::new();
        toggle.add_css_class("suggested-action");
        top.append(&dot);
        top.append(&summary);
        top.append(&open);
        top.append(&toggle);
        root.append(&top);

        let links = gtk::Grid::new();
        links.set_column_spacing(12);
        let page = link_row(&links, 0, "Page");
        let tv = link_row(&links, 1, "TV");
        root.append(&links);

        root.append(&heading("Connected"));
        let people = gtk::ListBox::new();
        people.set_selection_mode(gtk::SelectionMode::None);
        people.add_css_class("boxed-list");
        root.append(&people);

        let log_head = gtk::Box::new(gtk::Orientation::Horizontal, 8);
        let lh = heading("Log");
        lh.set_hexpand(true);
        let file = gtk::Button::with_label("Open the log file");
        file.add_css_class("flat");
        file.set_tooltip_text(Some(&log_path().display().to_string()));
        log_head.append(&lh);
        log_head.append(&file);
        root.append(&log_head);

        let view = gtk::TextView::new();
        view.set_editable(false);
        view.set_cursor_visible(false);
        view.set_monospace(true);
        view.set_wrap_mode(gtk::WrapMode::WordChar);
        view.set_left_margin(8);
        view.set_top_margin(6);
        let buffer = view.buffer();
        for (name, color) in [("warn", "#c88800"), ("error", "#e01b24"), ("tray", "#3584e4")] {
            buffer.create_tag(Some(name), &[("foreground", &color)]);
        }
        let end = buffer.create_mark(None, &buffer.end_iter(), false);
        let scroll = gtk::ScrolledWindow::builder().child(&view).vexpand(true).build();
        scroll.add_css_class("frame");
        root.append(&scroll);
        win.set_child(Some(&root));

        let w = Rc::new(Self { hub: hub.clone(), win, dot, summary, toggle, page, tv, people, view, end, scroll });

        {
            let hub = hub.clone();
            w.toggle.connect_clicked(move |_| {
                let up = hub.model.lock().unwrap().is_up();
                let _ = cmds.send(if up { Cmd::Stop } else { Cmd::Start });
            });
        }
        open.connect_clicked(glib::clone!(
            #[weak(rename_to = page)]
            w.page,
            move |_| desktop::open_url(&page.text(), None)
        ));
        file.connect_clicked(|_| desktop::open_url(&format!("file://{}", log_path().display()), None));
        w.win.connect_close_request(|win| {
            win.set_visible(false);
            glib::Propagation::Stop
        });
        // "3 min" ages move on while the window is open.
        let weak = Rc::downgrade(&w);
        glib::timeout_add_seconds_local(5, move || match weak.upgrade() {
            Some(w) => {
                if w.win.is_visible() {
                    w.refresh();
                }
                glib::ControlFlow::Continue
            }
            None => glib::ControlFlow::Break,
        });

        let lines: Vec<String> = hub.model.lock().unwrap().logs.iter().cloned().collect();
        for l in &lines {
            w.insert(l);
        }
        w.refresh();
        w
    }

    pub fn widget(&self) -> &gtk::ApplicationWindow {
        &self.win
    }

    /// Shows the window; `token` is the XDG activation token of the click (Wayland only raises
    /// a window that presents one, and GNOME's busy cursor stops when it's used).
    pub fn present(&self, token: Option<&str>) {
        if let Some(t) = token {
            self.win.set_startup_id(t);
        }
        self.win.present();
        self.view.scroll_mark_onscreen(&self.end);
    }

    pub fn refresh(&self) {
        let m = self.hub.model.lock().unwrap();
        let icon::Rgb(r, g, b) = m.color();
        self.dot.set_markup(&format!("<span size='x-large' foreground='#{r:02x}{g:02x}{b:02x}'>●</span>"));
        self.summary.set_text(&m.summary());
        let up = m.is_up();
        self.toggle.set_label(if up { "Stop" } else { "Start" });
        self.toggle.set_sensitive(m.run != crate::hub::Run::Stopping);
        if up {
            self.toggle.remove_css_class("suggested-action");
            self.toggle.add_css_class("destructive-action");
        } else {
            self.toggle.remove_css_class("destructive-action");
            self.toggle.add_css_class("suggested-action");
        }
        let s = m.status.as_ref();
        self.page.set_text(s.and_then(|s| s.page.as_deref()).unwrap_or("—"));
        self.tv.set_text(s.and_then(|s| s.tv.as_deref()).unwrap_or("—"));

        self.people.remove_all();
        let row = |text: String| {
            let l = gtk::Label::new(Some(&text));
            l.set_xalign(0.0);
            l.set_margin_top(6);
            l.set_margin_bottom(6);
            l.set_margin_start(10);
            self.people.append(&l);
        };
        match s {
            None => row("Not running".into()),
            Some(s) => {
                for x in &s.sessions {
                    row(format!("📱  {}   {}   connected {} ago", x.remote, x.transport, ago(x.since)));
                }
                for v in &s.tv_viewers {
                    row(format!("📺  {}   TV (HLS)   watching for {}", v.ip, ago(v.since)));
                }
                if s.sessions.is_empty() && s.tv_viewers.is_empty() {
                    row("Nobody".into());
                }
                if s.tv_running {
                    row("TV stream encoding".into());
                }
            }
        }
    }

    /// Appends a log line, following the end if the view was at the end.
    pub fn append(&self, line: &str) {
        let adj = self.scroll.vadjustment();
        let at_end = adj.value() + adj.page_size() >= adj.upper() - 4.0;
        self.insert(line);
        let buffer = self.view.buffer();
        let excess = buffer.line_count() - VIEW_LINES;
        if excess > 0
            && let Some(mut cut) = buffer.iter_at_line(excess)
        {
            buffer.delete(&mut buffer.start_iter(), &mut cut);
        }
        if at_end {
            self.view.scroll_mark_onscreen(&self.end);
        }
    }

    fn insert(&self, line: &str) {
        let buffer = self.view.buffer();
        let tag = if line.starts_with("[tray]") {
            Some("tray")
        } else if line.contains(" ERROR ") {
            Some("error")
        } else if line.contains(" WARN ") {
            Some("warn")
        } else {
            None
        };
        let mut end = buffer.end_iter();
        let text = format!("{line}\n");
        match tag {
            Some(t) => buffer.insert_with_tags_by_name(&mut end, &text, &[t]),
            None => buffer.insert(&mut end, &text),
        }
    }
}
