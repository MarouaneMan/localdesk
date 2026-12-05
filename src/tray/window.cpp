#include "tray/window.h"

#include <format>

#include "tray/desktop.h"

namespace ld::tray {
namespace {

// Lines kept in the log view.
constexpr int VIEW_LINES = 5000;

GtkWidget* heading(const char* text) {
    GtkWidget* l = gtk_label_new(text);
    gtk_label_set_xalign(GTK_LABEL(l), 0);
    gtk_widget_add_css_class(l, "heading");
    return l;
}

// "Page  https://…  [copy]" row in `grid`.
GtkWidget* link_row(GtkGrid* grid, int row, const char* name) {
    GtkWidget* n = gtk_label_new(name);
    gtk_label_set_xalign(GTK_LABEL(n), 0);
    gtk_widget_add_css_class(n, "dim-label");
    GtkWidget* url = gtk_label_new(nullptr);
    gtk_label_set_xalign(GTK_LABEL(url), 0);
    gtk_label_set_selectable(GTK_LABEL(url), TRUE);
    gtk_widget_set_hexpand(url, TRUE);
    gtk_label_set_ellipsize(GTK_LABEL(url), PANGO_ELLIPSIZE_END);
    GtkWidget* copy = gtk_button_new_from_icon_name("edit-copy-symbolic");
    gtk_widget_set_tooltip_text(copy, "Copy");
    gtk_widget_add_css_class(copy, "flat");
    g_signal_connect(copy, "clicked", G_CALLBACK(+[](GtkButton* b, gpointer url) {
                         gdk_clipboard_set_text(gtk_widget_get_clipboard(GTK_WIDGET(b)), gtk_label_get_text(GTK_LABEL(url)));
                     }),
                     url);
    gtk_grid_attach(grid, n, 0, row, 1, 1);
    gtk_grid_attach(grid, url, 1, row, 1, 1);
    gtk_grid_attach(grid, copy, 2, row, 1, 1);
    return url;
}

}  // namespace

Window::Window(GtkApplication* app, Hub& hub) : hub_(hub) {
    win_ = gtk_application_window_new(app);
    gtk_window_set_title(GTK_WINDOW(win_), "LocalDesk");
    gtk_window_set_default_size(GTK_WINDOW(win_), 920, 760);
    GtkWidget* root = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_widget_set_margin_top(root, 16);
    gtk_widget_set_margin_bottom(root, 16);
    gtk_widget_set_margin_start(root, 16);
    gtk_widget_set_margin_end(root, 16);

    // Status line: ● Running, 1 phone   [Open page] [Stop]
    GtkWidget* top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    dot_ = gtk_label_new(nullptr);
    summary_ = gtk_label_new(nullptr);
    gtk_label_set_xalign(GTK_LABEL(summary_), 0);
    gtk_widget_set_hexpand(summary_, TRUE);
    gtk_widget_add_css_class(summary_, "title-3");
    gtk_label_set_ellipsize(GTK_LABEL(summary_), PANGO_ELLIPSIZE_END);
    GtkWidget* open = gtk_button_new_with_label("Open the page");
    toggle_ = gtk_button_new();
    gtk_widget_add_css_class(toggle_, "suggested-action");
    gtk_box_append(GTK_BOX(top), dot_);
    gtk_box_append(GTK_BOX(top), summary_);
    gtk_box_append(GTK_BOX(top), open);
    gtk_box_append(GTK_BOX(top), toggle_);
    gtk_box_append(GTK_BOX(root), top);

    GtkWidget* links = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(links), 12);
    page_ = link_row(GTK_GRID(links), 0, "Page");
    tv_ = link_row(GTK_GRID(links), 1, "TV");
    gtk_box_append(GTK_BOX(root), links);

    // Settings of the server the tray starts (as in the menu): a change restarts it.
    gtk_box_append(GTK_BOX(root), heading("Settings"));
    GtkWidget* settings = gtk_grid_new();
    gtk_grid_set_column_spacing(GTK_GRID(settings), 12);
    gtk_grid_set_row_spacing(GTK_GRID(settings), 8);
    auto toggle = [](const char* label) { return gtk_toggle_button_new_with_label(label); };
    in_use_ = gtk_label_new(nullptr);
    gtk_widget_add_css_class(in_use_, "dim-label");
    add_choices(GTK_GRID(settings), 0, "Encoder",
                {{toggle("Automatic"), "auto"}, {toggle("NVENC"), "nvenc"}, {toggle("VAAPI"), "vaapi"}, {toggle("x264"), "x264"}},
                in_use_);
    add_choices(GTK_GRID(settings), 1, "Phone bitrate",
                {{toggle("8 Mbit/s"), "", 8'000'000}, {toggle("16 Mbit/s"), "", 16'000'000}, {toggle("25 Mbit/s"), "", 25'000'000}},
                nullptr);
    GtkWidget* note = gtk_label_new("A change restarts LocalDesk (phones reconnect by themselves). Started from a terminal, it uses its own options.");
    gtk_label_set_xalign(GTK_LABEL(note), 0);
    gtk_label_set_wrap(GTK_LABEL(note), TRUE);
    gtk_widget_add_css_class(note, "dim-label");
    gtk_widget_add_css_class(note, "caption");
    gtk_grid_attach(GTK_GRID(settings), note, 0, 2, 3, 1);
    gtk_box_append(GTK_BOX(root), settings);

    gtk_box_append(GTK_BOX(root), heading("Connected"));
    people_ = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(people_), GTK_SELECTION_NONE);
    gtk_widget_add_css_class(people_, "boxed-list");
    gtk_box_append(GTK_BOX(root), people_);

    GtkWidget* log_head = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget* lh = heading("Log");
    gtk_widget_set_hexpand(lh, TRUE);
    GtkWidget* file = gtk_button_new_with_label("Open the log file");
    gtk_widget_add_css_class(file, "flat");
    gtk_widget_set_tooltip_text(file, log_path().c_str());
    gtk_box_append(GTK_BOX(log_head), lh);
    gtk_box_append(GTK_BOX(log_head), file);
    gtk_box_append(GTK_BOX(root), log_head);

    view_ = gtk_text_view_new();
    gtk_text_view_set_editable(GTK_TEXT_VIEW(view_), FALSE);
    gtk_text_view_set_cursor_visible(GTK_TEXT_VIEW(view_), FALSE);
    gtk_text_view_set_monospace(GTK_TEXT_VIEW(view_), TRUE);
    gtk_text_view_set_wrap_mode(GTK_TEXT_VIEW(view_), GTK_WRAP_WORD_CHAR);
    gtk_text_view_set_left_margin(GTK_TEXT_VIEW(view_), 8);
    gtk_text_view_set_top_margin(GTK_TEXT_VIEW(view_), 6);
    GtkTextBuffer* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view_));
    gtk_text_buffer_create_tag(buffer, "warn", "foreground", "#c88800", nullptr);
    gtk_text_buffer_create_tag(buffer, "error", "foreground", "#e01b24", nullptr);
    gtk_text_buffer_create_tag(buffer, "tray", "foreground", "#3584e4", nullptr);
    GtkTextIter it;
    gtk_text_buffer_get_end_iter(buffer, &it);
    end_ = gtk_text_buffer_create_mark(buffer, nullptr, &it, FALSE);
    scroll_ = gtk_scrolled_window_new();
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(scroll_), view_);
    gtk_widget_set_vexpand(scroll_, TRUE);
    gtk_widget_add_css_class(scroll_, "frame");
    gtk_scrolled_window_set_min_content_height(GTK_SCROLLED_WINDOW(scroll_), 120);
    // Follow new lines while the view is at the bottom. Decided when the position changes, not
    // per line: a scroll only happens at the next layout, so during a burst of lines the view
    // isn't at the bottom yet when the next one arrives. Lines added below don't move the
    // position, so only a scroll (the user's, or ours to the end) changes this.
    g_signal_connect(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll_)), "value-changed",
                     G_CALLBACK(+[](GtkAdjustment* adj, gpointer self) {
                         static_cast<Window*>(self)->follow_ = gtk_adjustment_get_value(adj) + gtk_adjustment_get_page_size(adj) >=
                                                               gtk_adjustment_get_upper(adj) - 4.0;
                     }),
                     this);
    // GtkTextView measures new lines lazily, so the log keeps growing after the scroll to the
    // end: stay at the bottom while following.
    g_signal_connect(gtk_scrolled_window_get_vadjustment(GTK_SCROLLED_WINDOW(scroll_)), "changed",
                     G_CALLBACK(+[](GtkAdjustment* adj, gpointer self) {
                         if (static_cast<Window*>(self)->follow_) {
                             gtk_adjustment_set_value(adj, gtk_adjustment_get_upper(adj) - gtk_adjustment_get_page_size(adj));
                         }
                     }),
                     this);
    gtk_box_append(GTK_BOX(root), scroll_);
    // A window shorter than all this (a small screen, a half-tiled window) scrolls instead of
    // cutting off the bottom.
    GtkWidget* outer = gtk_scrolled_window_new();
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(outer), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    gtk_scrolled_window_set_child(GTK_SCROLLED_WINDOW(outer), root);
    gtk_window_set_child(GTK_WINDOW(win_), outer);

    g_signal_connect(toggle_, "clicked", G_CALLBACK(+[](GtkButton*, gpointer self) {
                         auto& hub = static_cast<Window*>(self)->hub_;
                         hub.command(hub.model.is_up() ? Cmd::Stop : Cmd::Start);
                     }),
                     this);
    g_signal_connect(open, "clicked", G_CALLBACK(+[](GtkButton*, gpointer self) {
                         desktop::open_url(gtk_label_get_text(GTK_LABEL(static_cast<Window*>(self)->page_)), std::nullopt);
                     }),
                     this);
    g_signal_connect(file, "clicked", G_CALLBACK(+[](GtkButton*, gpointer) {
                         desktop::open_url("file://" + log_path().string(), std::nullopt);
                     }),
                     nullptr);
    // Closing only hides it.
    g_signal_connect(win_, "close-request", G_CALLBACK(+[](GtkWindow* w, gpointer) -> gboolean {
                         gtk_widget_set_visible(GTK_WIDGET(w), FALSE);
                         return TRUE;
                     }),
                     nullptr);
    // "3 min" ages move on while the window is open.
    timer_ = g_timeout_add_seconds(5, [](gpointer self) -> gboolean {
        auto* w = static_cast<Window*>(self);
        if (gtk_widget_get_visible(w->win_)) w->refresh();
        return G_SOURCE_CONTINUE;
    }, this);

    for (auto& l : hub_.model.logs) insert(l);
    refresh();
}

void Window::add_choices(GtkGrid* grid, int row, const char* name, std::vector<Choice> choices, GtkWidget* extra) {
    GtkWidget* n = gtk_label_new(name);
    gtk_label_set_xalign(GTK_LABEL(n), 0);
    gtk_widget_add_css_class(n, "dim-label");
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_widget_add_css_class(box, "linked");
    GtkToggleButton* group = nullptr;
    for (auto& c : choices) {
        if (group) gtk_toggle_button_set_group(GTK_TOGGLE_BUTTON(c.button), group);
        else group = GTK_TOGGLE_BUTTON(c.button);
        gtk_box_append(GTK_BOX(box), c.button);
        g_signal_connect(c.button, "toggled", G_CALLBACK(+[](GtkToggleButton* b, gpointer self) {
                             auto* w = static_cast<Window*>(self);
                             if (w->syncing_ || !gtk_toggle_button_get_active(b)) return;
                             for (auto& c : w->choices_) {
                                 if (c.button != GTK_WIDGET(b)) continue;
                                 Choice pick = c;  // change_settings refreshes the window
                                 w->hub_.change_settings([&](Settings& s) {
                                     if (!pick.encoder.empty()) s.encoder = pick.encoder;
                                     else s.bitrate = pick.bitrate;
                                 });
                                 return;
                             }
                         }),
                         this);
        choices_.push_back(std::move(c));
    }
    gtk_widget_set_halign(box, GTK_ALIGN_START);
    gtk_grid_attach(grid, n, 0, row, 1, 1);
    gtk_grid_attach(grid, box, 1, row, 1, 1);
    if (extra) gtk_grid_attach(grid, extra, 2, row, 1, 1);
}

// The toggles follow the settings; encoders the last server found unusable are greyed out,
// with the reason as their tooltip.
void Window::sync_settings() {
    const Model& m = hub_.model;
    syncing_ = true;
    for (auto& c : choices_) {
        bool on = c.encoder.empty() ? m.settings.bitrate == c.bitrate : m.settings.encoder == c.encoder;
        gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(c.button), on);
        std::string why;
        for (auto& e : m.encoders)
            if (e.name == c.encoder) why = e.error;
        gtk_widget_set_sensitive(c.button, why.empty() || on);
        gtk_widget_set_tooltip_text(c.button, why.empty() ? nullptr : ("Not available: " + why).c_str());
    }
    syncing_ = false;
    std::string in_use = m.status && m.status->encoder ? *m.status->encoder : "";
    gtk_label_set_text(GTK_LABEL(in_use_), in_use.empty() ? "" : ("in use: " + in_use).c_str());
}

Window::~Window() {
    if (timer_) g_source_remove(timer_);
}

void Window::present(const std::optional<std::string>& token) {
    if (token) gtk_window_set_startup_id(GTK_WINDOW(win_), token->c_str());
    gtk_window_present(GTK_WINDOW(win_));
    gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(view_), end_);
}

void Window::refresh() {
    const Model& m = hub_.model;
    auto c = m.color();
    auto markup = std::format("<span size='x-large' foreground='#{:02x}{:02x}{:02x}'>●</span>", c.r, c.g, c.b);
    gtk_label_set_markup(GTK_LABEL(dot_), markup.c_str());
    gtk_label_set_text(GTK_LABEL(summary_), m.summary().c_str());
    bool up = m.is_up();
    gtk_button_set_label(GTK_BUTTON(toggle_), up ? "Stop" : "Start");
    gtk_widget_set_sensitive(toggle_, m.run.kind != Run::Stopping);
    gtk_widget_remove_css_class(toggle_, up ? "suggested-action" : "destructive-action");
    gtk_widget_add_css_class(toggle_, up ? "destructive-action" : "suggested-action");
    sync_settings();
    const status::Snapshot* s = m.status ? &*m.status : nullptr;
    gtk_label_set_text(GTK_LABEL(page_), s && s->page ? s->page->c_str() : "—");
    gtk_label_set_text(GTK_LABEL(tv_), s && s->tv ? s->tv->c_str() : "—");

    gtk_list_box_remove_all(GTK_LIST_BOX(people_));
    auto row = [&](const std::string& text) {
        GtkWidget* l = gtk_label_new(text.c_str());
        gtk_label_set_xalign(GTK_LABEL(l), 0);
        gtk_widget_set_margin_top(l, 6);
        gtk_widget_set_margin_bottom(l, 6);
        gtk_widget_set_margin_start(l, 10);
        gtk_list_box_append(GTK_LIST_BOX(people_), l);
    };
    if (!s) {
        row("Not running");
        return;
    }
    for (auto& x : s->sessions) row(std::format("📱  {}   {}   connected {} ago", x.remote, x.transport, ago(x.since)));
    for (auto& v : s->tv_viewers) row(std::format("📺  {}   TV (HLS)   watching for {}", v.ip, ago(v.since)));
    if (s->sessions.empty() && s->tv_viewers.empty()) row("Nobody");
    if (s->tv_running) row("TV stream encoding");
}

void Window::append(const std::string& line) {
    insert(line);
    GtkTextBuffer* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view_));
    int excess = gtk_text_buffer_get_line_count(buffer) - VIEW_LINES;
    if (excess > 0) {
        GtkTextIter start, cut;
        gtk_text_buffer_get_start_iter(buffer, &start);
        if (gtk_text_buffer_get_iter_at_line(buffer, &cut, excess)) gtk_text_buffer_delete(buffer, &start, &cut);
    }
    if (follow_) gtk_text_view_scroll_mark_onscreen(GTK_TEXT_VIEW(view_), end_);
}

void Window::insert(const std::string& line) {
    GtkTextBuffer* buffer = gtk_text_view_get_buffer(GTK_TEXT_VIEW(view_));
    const char* tag = nullptr;
    if (line.starts_with("[tray]")) tag = "tray";
    else if (line.find(" ERROR ") != std::string::npos) tag = "error";
    else if (line.find(" WARN ") != std::string::npos) tag = "warn";
    GtkTextIter end;
    gtk_text_buffer_get_end_iter(buffer, &end);
    std::string text = line + "\n";
    if (tag) gtk_text_buffer_insert_with_tags_by_name(buffer, &end, text.c_str(), int(text.size()), tag, nullptr);
    else gtk_text_buffer_insert(buffer, &end, text.c_str(), int(text.size()));
}

}  // namespace ld::tray
