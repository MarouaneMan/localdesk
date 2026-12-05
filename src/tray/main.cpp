// `localdesk-tray`: LocalDesk in the top bar. Starts and stops `localdesk`, shows its state in
// the icon (color + viewer count) and menu, and its log and connections in a window.
//
// Everything runs on the GLib main loop: GTK (the window), D-Bus (the tray icon), the child
// process and the status socket. They share tray::Hub.
//
// Launched by hand it opens its window; `--background` (the login entry) starts in the top bar
// only. `--start` also starts the server right away. Launching it again while it runs opens the
// window of the running one (GTK's single-instance application).

#include <gtk/gtk.h>

#include <cstdio>
#include <utility>
#include <cstring>
#include <memory>
#include <optional>
#include <string>

#include "tray/demo.h"
#include "tray/desktop.h"
#include "tray/hub.h"
#include "tray/sni.h"
#include "tray/supervisor.h"
#include "tray/window.h"

using namespace ld::tray;

namespace {

struct App {
    GtkApplication* gtk = nullptr;
    bool start_now = false;
    bool background = false;  // no window on our own start
    bool first_activation = true;
    Hub hub;
    std::unique_ptr<Supervisor> supervisor;
    std::unique_ptr<Sni> sni;
    std::unique_ptr<Window> window;

    void show(const std::optional<std::string>& token) {
        if (!window) window = std::make_unique<Window>(gtk, hub);
        window->present(token);
    }
};

void startup(GtkApplication* gtk, App* app) {
    // No window most of the time: keep running anyway.
    g_application_hold(G_APPLICATION(gtk));
    try {
        desktop::install_app_entry();
    } catch (const std::exception& e) {
        fprintf(stderr, "localdesk-tray: writing the app entry: %s\n", e.what());
    }
    Hub& hub = app->hub;
    hub.model.settings = Settings::load(settings_path());
    hub.show = [app](std::optional<std::string> t) { app->show(t); };
    hub.quit = [app] { g_application_quit(G_APPLICATION(app->gtk)); };
    hub.on_log = [app](const std::string& line) {
        if (app->window) app->window->append(line);
    };
    hub.on_changed.push_back([app] {
        if (app->sni) app->sni->refresh();
        if (app->window) app->window->refresh();
    });
    app->supervisor = std::make_unique<Supervisor>(hub);
    hub.command = [app](Cmd c) { app->supervisor->handle(c); };
    app->sni = std::make_unique<Sni>(hub, [app](const std::string& e) {
        // May be called from the constructor: defer, so `app->sni` is set by then.
        g_idle_add_once([](gpointer data) {
            std::unique_ptr<std::pair<App*, std::string>> ctx(static_cast<std::pair<App*, std::string>*>(data));
            ctx->first->hub.note("no tray icon (" + ctx->second + "); is the AppIndicator extension on?");
            ctx->first->show(std::nullopt);
        }, new std::pair<App*, std::string>(app, e));
    });
    if (app->start_now) hub.command(Cmd::Start);
}

}  // namespace

int main(int argc, char** argv) {
    bool start_now = false, background = false;
    std::optional<std::string> screenshot;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--start") {
            start_now = true;
        } else if (a == "--background") {
            background = true;
        } else if (a == "--screenshot") {
            // Docs only: the window with made-up data, rendered to a PNG (see demo.cpp).
            if (i + 1 >= argc) {
                fprintf(stderr, "--screenshot needs a file name\n");
                return 1;
            }
            screenshot = argv[++i];
        } else if (a == "-h" || a == "--help") {
            printf("localdesk-tray [--start] [--background]\n\nLocalDesk in the top bar.\n"
                   "  --start       start the server right away\n"
                   "  --background  don't open the window (used at login)\n");
            return 0;
        } else {
            fprintf(stderr, "unknown argument \"%s\" (try --help)\n", a.c_str());
            return 1;
        }
    }

    if (screenshot) {
        // Its own app id and no D-Bus uniqueness: works while the real tray runs.
        auto id = std::string(desktop::APP_ID) + ".Screenshot";
        GtkApplication* gtk = gtk_application_new(id.c_str(), G_APPLICATION_NON_UNIQUE);
        struct Ctx {
            Hub hub;
            std::string out;
        } ctx{{}, *screenshot};
        g_signal_connect(gtk, "activate", G_CALLBACK(+[](GtkApplication* gtk, gpointer data) {
                             auto* c = static_cast<Ctx*>(data);
                             ld::tray::screenshot(gtk, c->hub, c->out);
                         }),
                         &ctx);
        int r = g_application_run(G_APPLICATION(gtk), 0, nullptr);
        g_object_unref(gtk);
        return r;
    }

    App app;
    app.start_now = start_now;
    app.background = background;
    app.gtk = gtk_application_new(desktop::APP_ID, G_APPLICATION_DEFAULT_FLAGS);
    g_signal_connect(app.gtk, "startup", G_CALLBACK(+[](GtkApplication* gtk, gpointer data) { startup(gtk, static_cast<App*>(data)); }),
                     &app);
    // The first activation is our own start (window unless --background); later ones are the
    // user launching us again.
    g_signal_connect(app.gtk, "activate", G_CALLBACK(+[](GtkApplication*, gpointer data) {
                         auto* app = static_cast<App*>(data);
                         bool ours = std::exchange(app->first_activation, false);
                         if (!ours || !app->background) app->show(std::nullopt);
                     }),
                     &app);
    // GTK must not see our arguments.
    int r = g_application_run(G_APPLICATION(app.gtk), 0, nullptr);
    app.window.reset();
    app.sni.reset();
    app.supervisor.reset();
    g_object_unref(app.gtk);
    return r;
}
