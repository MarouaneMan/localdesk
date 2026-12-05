// `localdesk-tray --screenshot <file.png>`: renders the status window with made-up data (no
// real names, addresses or logs) to a PNG, for the README. Regenerate docs/tray-window.png with
// it after changing the window.

#include "tray/demo.h"

#include <cstdio>

#include "tray/window.h"

namespace ld::tray {
namespace {

const char* const LOG[] = {
    "[tray] running /usr/local/bin/localdesk --encoder auto --bitrate 16000000",
    "2026-11-14T18:00:01.102Z  INFO capture::portal: screencast started (with input) node_id=96 size=(2560, 1440) restored=true pointer=true",
    "2026-11-14T18:00:01.391Z  INFO capture::stream: negotiated BGRx 2560x1440 modifier 0x0300000000606010, max 59.95 fps",
    "2026-11-14T18:00:01.447Z  INFO localdesk: screen capture started: 1920x1080, 16000000 bit/s, nvenc",
    "2026-11-14T18:00:01.448Z  INFO transport: WebTransport listening on udp/4433",
    "2026-11-14T18:00:01.448Z  INFO transport::ws: WebSocket listening on tcp/4433",
    "2026-11-14T18:00:01.448Z  INFO localdesk: open https://desk.local:8443",
    "2026-11-14T18:00:01.449Z  INFO localdesk: TV: http://desk.local:8080/tv.m3u (starts when a player opens it)",
    "2026-11-14T18:02:13.880Z  INFO localdesk: session started remote=192.168.1.20:52144 transport=WebSocket",
    "2026-11-14T18:05:40.217Z  INFO localdesk::hls: tv: stream starting",
    "2026-11-14T18:05:40.251Z  INFO capture::audio: audio: S16LE 48000 Hz, 2 channels",
    "2026-11-14T18:05:50.223Z  INFO localdesk::hls: tv: 60.0 fps, 6.84 Mbit/s, encode 4.5 ms avg, 0 frame slots skipped, audio: 0 samples of silence added, 0 dropped",
    "2026-11-14T18:06:00.224Z  INFO localdesk::hls: tv: 60.0 fps, 8.91 Mbit/s, encode 4.6 ms avg, 0 frame slots skipped, audio: 0 samples of silence added, 0 dropped",
    "2026-11-14T18:06:02.513Z  WARN localdesk: client requested a keyframe remote=192.168.1.20:52144 seq=9120",
};

struct Shot {
    GtkApplication* app;
    Window* win;
    std::string out;
};

bool render(GtkWidget* w, const std::string& out) {
    int width = gtk_widget_get_width(w), height = gtk_widget_get_height(w);
    GdkPaintable* paintable = gtk_widget_paintable_new(w);
    GtkSnapshot* snapshot = gtk_snapshot_new();
    gdk_paintable_snapshot(paintable, snapshot, width, height);
    GskRenderNode* node = gtk_snapshot_free_to_node(snapshot);
    g_object_unref(paintable);
    if (!node) {
        fprintf(stderr, "screenshot failed: nothing drawn\n");
        return false;
    }
    GskRenderer* renderer = gtk_native_get_renderer(gtk_widget_get_native(w));
    graphene_rect_t r = GRAPHENE_RECT_INIT(0, 0, float(width), float(height));
    GdkTexture* texture = gsk_renderer_render_texture(renderer, node, &r);
    bool ok = gdk_texture_save_to_png(texture, out.c_str());
    g_object_unref(texture);
    gsk_render_node_unref(node);
    if (!ok) fprintf(stderr, "screenshot failed: writing %s\n", out.c_str());
    return ok;
}

}  // namespace

void screenshot(GtkApplication* app, Hub& hub, const std::string& out) {
    Model& m = hub.model;
    m.run = {Run::Running, true};
    m.child = 1;
    status::Snapshot s;
    s.page = "https://desk.local:8443";
    s.tv = "http://desk.home:8080/tv.m3u";
    s.tv_running = true;
    s.sessions.push_back({1, "192.168.1.20", "WebSocket", status::now() - 4 * 60});
    s.tv_viewers.push_back({"192.168.1.30", status::now() - 26 * 60});
    s.encoder = "nvenc";
    s.encoders = {{"nvenc", ""}, {"vaapi", "no VAAPI device"}, {"x264", ""}};
    m.encoders = s.encoders;
    m.status = s;
    m.logs.assign(std::begin(LOG), std::end(LOG));
    auto* shot = new Shot{app, new Window(app, hub), out};
    shot->win->present(std::nullopt);
    // Give it time to lay out and draw once.
    g_timeout_add(800, [](gpointer data) -> gboolean {
        auto* shot = static_cast<Shot*>(data);
        if (render(shot->win->widget(), shot->out)) printf("wrote %s\n", shot->out.c_str());
        g_application_quit(G_APPLICATION(shot->app));
        return G_SOURCE_REMOVE;
    }, shot);
}

}  // namespace ld::tray
