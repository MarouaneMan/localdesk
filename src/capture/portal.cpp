#include "capture/portal.h"

#include <utility>
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <openssl/rand.h>

#include <algorithm>
#include <atomic>
#include <format>
#include <functional>
#include <thread>

#include "common/log.h"
#include "common/sync.h"
#include "common/util.h"

namespace ld::capture {
namespace {

constexpr const char* TARGET = "capture::portal";
constexpr const char* DEST = "org.freedesktop.portal.Desktop";
constexpr const char* PATH = "/org/freedesktop/portal/desktop";
constexpr const char* SCREENCAST = "org.freedesktop.portal.ScreenCast";
constexpr const char* REMOTE = "org.freedesktop.portal.RemoteDesktop";

constexpr uint32_t SOURCE_MONITOR = 1;
constexpr uint32_t CURSOR_EMBEDDED = 2;
constexpr uint32_t DEVICE_POINTER = 2;
constexpr uint32_t PERSIST_EXPLICITLY_REVOKED = 2;

[[noreturn]] void fail_gerror(const std::string& what, GError* e) {
    std::string msg = what + ": " + (e ? e->message : "unknown error");
    if (e) g_error_free(e);
    fail(msg);
}

std::string new_token() {
    static std::atomic<int> n{0};
    uint32_t r = 0;
    RAND_bytes(reinterpret_cast<unsigned char*>(&r), sizeof r);
    return std::format("localdesk{}_{}", n++, r);
}

// A portal request: calls `method` with `make_args(handle_token)` and waits for its Response.
// Returns the results dict (owned), or throws when the user cancelled or it failed.
GVariant* request(GDBusConnection* bus, const char* iface, const char* method,
                  const std::function<GVariant*(const std::string&)>& make_args) {
    std::string token = new_token();
    std::string sender = g_dbus_connection_get_unique_name(bus) + 1;  // without ':'
    std::ranges::replace(sender, '.', '_');
    std::string path = std::format("{}/request/{}/{}", PATH, sender, token);

    struct Wait {
        bool done = false;
        uint32_t response = 2;
        GVariant* results = nullptr;
    } wait;
    GMainContext* ctx = g_main_context_new();
    g_main_context_push_thread_default(ctx);
    // Subscribed before the call, so a fast answer isn't missed.
    guint sub = g_dbus_connection_signal_subscribe(
        bus, DEST, "org.freedesktop.portal.Request", "Response", path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NO_MATCH_RULE,
        [](GDBusConnection*, const gchar*, const gchar*, const gchar*, const gchar*, GVariant* params, gpointer data) {
            auto* w = static_cast<Wait*>(data);
            g_variant_get(params, "(u@a{sv})", &w->response, &w->results);
            w->done = true;
        },
        &wait, nullptr);
    // The match rule by hand (NO_MATCH_RULE above): GDBus would add it asynchronously.
    std::string rule = std::format("type='signal',sender='{}',interface='org.freedesktop.portal.Request',member='Response',path='{}'", DEST, path);
    GError* err = nullptr;
    GVariant* r = g_dbus_connection_call_sync(bus, "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                                              "AddMatch", g_variant_new("(s)", rule.c_str()), nullptr,
                                              G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &err);
    if (r) g_variant_unref(r);
    g_clear_error(&err);

    r = g_dbus_connection_call_sync(bus, DEST, PATH, iface, method, make_args(token), G_VARIANT_TYPE("(o)"),
                                    G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &err);
    auto cleanup = [&] {
        g_dbus_connection_signal_unsubscribe(bus, sub);
        g_main_context_pop_thread_default(ctx);
        g_main_context_unref(ctx);
    };
    if (!r) {
        cleanup();
        fail_gerror(std::format("{}.{}", iface, method), err);
    }
    g_variant_unref(r);
    while (!wait.done) g_main_context_iteration(ctx, TRUE);
    cleanup();
    if (wait.response != 0) {
        if (wait.results) g_variant_unref(wait.results);
        fail(std::format("{}: {}", method, wait.response == 1 ? "cancelled (the share dialog was closed)" : "the portal refused"));
    }
    return wait.results;
}

// The options dict with handle_token, plus whatever `add` puts in.
GVariant* options(const std::string& token, const std::function<void(GVariantBuilder*)>& add = {}) {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&b, "{sv}", "handle_token", g_variant_new_string(token.c_str()));
    if (add) add(&b);
    return g_variant_builder_end(&b);
}

std::string lookup_string(GVariant* dict, const char* key) {
    const char* s = nullptr;
    if (!g_variant_lookup(dict, key, "&s", &s) || !s) return {};
    return s;
}

std::filesystem::path token_path(const char* name) { return state_dir() / name; }

std::optional<std::string> read_token(const std::filesystem::path& p) {
    try {
        return read_file(p);
    } catch (...) {
        return std::nullopt;
    }
}

// GNOME hands out a new token each time; the old one stops working.
void save_new_token(const std::filesystem::path& p, const std::string& token) {
    if (token.empty()) return;
    try {
        std::filesystem::create_directories(p.parent_path());
        write_file(p, token);
    } catch (const std::exception& e) {
        log::warn(TARGET, "could not save restore token to {}: {}", p.string(), e.what());
    }
}

struct Stream {
    uint32_t node_id = 0;
    std::optional<std::pair<int, int>> size;
};

Stream first_stream(GVariant* results) {
    GVariant* streams = g_variant_lookup_value(results, "streams", G_VARIANT_TYPE("a(ua{sv})"));
    if (!streams || g_variant_n_children(streams) == 0) {
        if (streams) g_variant_unref(streams);
        fail("portal returned no stream");
    }
    Stream s;
    GVariant* props = nullptr;
    g_variant_get_child(streams, 0, "(u@a{sv})", &s.node_id, &props);
    int w, h;
    if (g_variant_lookup(props, "size", "(ii)", &w, &h)) s.size = {w, h};
    g_variant_unref(props);
    g_variant_unref(streams);
    return s;
}

std::string size_text(const std::optional<std::pair<int, int>>& s) {
    return s ? std::format("{}x{}", s->first, s->second) : "unknown";
}

}  // namespace

enum class EventKind { Move, Click };
struct Event {
    EventKind kind;
    Button button;
    double x, y;
};

// Pointer events go to the portal from one worker thread, one call at a time, each waiting for
// its reply: the portal may handle concurrent calls out of order, and a button release handled
// before its press leaves the button held down for the whole desktop. Callers only queue, so a
// send loop never waits on D-Bus.
struct Remote {
    GDBusConnection* bus;
    std::string session;
    uint32_t node_id;
    // Stream size in the compositor's (logical) pixels: the space of absolute motion.
    double width, height;
    Channel<Event> events;
    std::thread worker;

    Remote(GDBusConnection* b, std::string s, uint32_t node, double w, double h)
        : bus(b), session(std::move(s)), node_id(node), width(w), height(h) {
        g_object_ref(bus);
        worker = std::thread([this] { run(); });
    }

    ~Remote() {
        events.close();
        worker.join();
        g_object_unref(bus);
    }

    Remote(const Remote&) = delete;
    Remote& operator=(const Remote&) = delete;

    void run() {
        std::optional<Event> next;
        for (;;) {
            Event ev;
            if (next) {
                ev = *std::exchange(next, std::nullopt);
            } else if (auto e = events.pop()) {
                ev = *e;
            } else {
                return;  // closed
            }
            // Skip to the newest move; keep whatever came after it for the next round.
            while (ev.kind == EventKind::Move) {
                auto e = events.try_pop();
                if (!e) break;
                if (e->kind == EventKind::Move) {
                    ev = *e;
                } else {
                    next = e;
                    break;
                }
            }
            try {
                apply(ev);
            } catch (const std::exception& e) {
                log::warn(TARGET, "pointer input failed: {}", e.what());
            }
        }
    }

    void call(const char* method, GVariant* args) {
        GError* err = nullptr;
        GVariant* r = g_dbus_connection_call_sync(bus, DEST, PATH, REMOTE, method, args, nullptr, G_DBUS_CALL_FLAGS_NONE, -1,
                                                  nullptr, &err);
        if (!r) fail_gerror(method, err);
        g_variant_unref(r);
    }

    void button(int code, bool pressed) {
        call("NotifyPointerButton", g_variant_new("(oa{sv}iu)", session.c_str(), nullptr, code, pressed ? 1u : 0u));
    }

    void apply(const Event& ev) {
        // 0..1 onto the first..last pixel: the portal refuses a position on the far edge
        // (x == width), where a hard swipe pins the pointer.
        double x = std::clamp(ev.x, 0.0, 1.0) * std::max(width - 1, 0.0);
        double y = std::clamp(ev.y, 0.0, 1.0) * std::max(height - 1, 0.0);
        try {
            call("NotifyPointerMotionAbsolute", g_variant_new("(oa{sv}udd)", session.c_str(), nullptr, node_id, x, y));
        } catch (const std::exception& e) {
            // A click still happens, wherever the pointer is.
            if (ev.kind != EventKind::Click) throw;
            log::warn(TARGET, "pointer input failed: {}", e.what());
        }
        if (ev.kind != EventKind::Click) return;
        // Linux input event codes: BTN_LEFT, BTN_RIGHT.
        int code = ev.button == Button::Left ? 0x110 : 0x111;
        button(code, true);
        // Once pressed, the button must come back up: try the release twice.
        try {
            button(code, false);
        } catch (const std::exception& e) {
            log::warn(TARGET, "pointer release failed, retrying: {}", e.what());
            button(code, false);
        }
    }
};

void Input::move_to(double x, double y) const { remote_->events.push({EventKind::Move, Button::Left, x, y}); }

void Input::click(Button button, double x, double y) const { remote_->events.push({EventKind::Click, button, x, y}); }

std::unique_ptr<Portal> Portal::open(bool input) {
    std::unique_ptr<Portal> p(new Portal);
    GError* err = nullptr;
    p->bus_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (!p->bus_) fail_gerror("connecting to the session bus", err);
    GDBusConnection* bus = p->bus_;
    const char* iface = input ? REMOTE : SCREENCAST;

    auto token_file = token_path(input ? "restore_token_remote" : "restore_token");
    auto old_token = read_token(token_file);

    GVariant* created = request(bus, iface, "CreateSession", [&](const std::string& t) {
        return g_variant_new("(@a{sv})", options(t, [&](GVariantBuilder* b) {
                                 g_variant_builder_add(b, "{sv}", "session_handle_token", g_variant_new_string(new_token().c_str()));
                             }));
    });
    p->session_ = lookup_string(created, "session_handle");
    g_variant_unref(created);
    if (p->session_.empty()) fail("CreateSession: no session handle");
    const char* session = p->session_.c_str();

    auto sources = [&](GVariantBuilder* b, bool persist) {
        g_variant_builder_add(b, "{sv}", "types", g_variant_new_uint32(SOURCE_MONITOR));
        g_variant_builder_add(b, "{sv}", "multiple", g_variant_new_boolean(false));
        g_variant_builder_add(b, "{sv}", "cursor_mode", g_variant_new_uint32(CURSOR_EMBEDDED));
        if (persist) {
            g_variant_builder_add(b, "{sv}", "persist_mode", g_variant_new_uint32(PERSIST_EXPLICITLY_REVOKED));
            if (old_token) g_variant_builder_add(b, "{sv}", "restore_token", g_variant_new_string(old_token->c_str()));
        }
    };

    try {
        if (input) {
            // Persistence belongs to the RemoteDesktop side; the screen cast must not ask for it.
            g_variant_unref(request(bus, REMOTE, "SelectDevices", [&](const std::string& t) {
                return g_variant_new("(o@a{sv})", session, options(t, [&](GVariantBuilder* b) {
                                         g_variant_builder_add(b, "{sv}", "types", g_variant_new_uint32(DEVICE_POINTER));
                                         g_variant_builder_add(b, "{sv}", "persist_mode", g_variant_new_uint32(PERSIST_EXPLICITLY_REVOKED));
                                         if (old_token) {
                                             g_variant_builder_add(b, "{sv}", "restore_token", g_variant_new_string(old_token->c_str()));
                                         }
                                     }));
            }));
        }
        g_variant_unref(request(bus, SCREENCAST, "SelectSources", [&](const std::string& t) {
            return g_variant_new("(o@a{sv})", session, options(t, [&](GVariantBuilder* b) { sources(b, !input); }));
        }));
        GVariant* started = request(bus, iface, "Start", [&](const std::string& t) {
            return g_variant_new("(os@a{sv})", session, "", options(t));
        });
        save_new_token(token_file, lookup_string(started, "restore_token"));
        Stream stream;
        try {
            stream = first_stream(started);
        } catch (...) {
            g_variant_unref(started);
            throw;
        }
        p->node_id_ = stream.node_id;
        if (!input) {
            g_variant_unref(started);
            log::info(TARGET, "screencast started (view only) node_id={} size={} restored={}", stream.node_id,
                      size_text(stream.size), old_token.has_value());
            return p;
        }
        uint32_t devices = 0;
        g_variant_lookup(started, "devices", "u", &devices);
        g_variant_unref(started);
        if (!stream.size) fail("portal gave no stream size; can't map clicks");
        bool pointer = devices & DEVICE_POINTER;
        if (!pointer) log::warn(TARGET, "pointer control was not granted: clicks will be ignored");
        log::info(TARGET, "screencast started (with input) node_id={} size={} restored={} pointer={}", stream.node_id,
                  size_text(stream.size), old_token.has_value(), pointer);
        p->remote_ = std::make_shared<Remote>(bus, p->session_, stream.node_id, stream.size->first, stream.size->second);
        return p;
    } catch (...) {
        p->close();
        throw;
    }
}

Portal::~Portal() {
    remote_.reset();
    if (bus_) g_object_unref(bus_);
}

std::optional<Input> Portal::input() const {
    if (!remote_) return std::nullopt;
    return Input(remote_);
}

int Portal::pipewire_fd() {
    GError* err = nullptr;
    GUnixFDList* fds = nullptr;
    GVariant* r = g_dbus_connection_call_with_unix_fd_list_sync(
        bus_, DEST, PATH, SCREENCAST, "OpenPipeWireRemote",
        g_variant_new("(o@a{sv})", session_.c_str(), g_variant_new_array(G_VARIANT_TYPE("{sv}"), nullptr, 0)),
        G_VARIANT_TYPE("(h)"), G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &fds, nullptr, &err);
    if (!r) fail_gerror("OpenPipeWireRemote", err);
    int index = -1;
    g_variant_get(r, "(h)", &index);
    g_variant_unref(r);
    int fd = fds ? g_unix_fd_list_get(fds, index, &err) : -1;
    if (fds) g_object_unref(fds);
    if (fd < 0) fail_gerror("OpenPipeWireRemote: no fd", err);
    return fd;
}

void Portal::close() {
    if (closed_ || session_.empty()) return;
    closed_ = true;
    GError* err = nullptr;
    GVariant* r = g_dbus_connection_call_sync(bus_, DEST, session_.c_str(), "org.freedesktop.portal.Session", "Close",
                                              nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &err);
    if (r) {
        g_variant_unref(r);
    } else {
        log::warn(TARGET, "closing the portal session: {}", err ? err->message : "?");
        g_clear_error(&err);
    }
}

}  // namespace ld::capture
