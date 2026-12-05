#include "tray/sni.h"

#include <unistd.h>

#include <algorithm>
#include <cstdio>
#include <utility>
#include <format>

#include "tray/desktop.h"
#include "tray/startup.h"

namespace ld::tray {
namespace {

constexpr const char* ITEM_PATH = "/StatusNotifierItem";
constexpr const char* MENU_PATH = "/MenuBar";
constexpr const char* ITEM_IFACE = "org.kde.StatusNotifierItem";
constexpr const char* MENU_IFACE = "com.canonical.dbusmenu";

constexpr const char* XML = R"XML(<node>
  <interface name="org.kde.StatusNotifierItem">
    <method name="ContextMenu"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
    <method name="Activate"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
    <method name="SecondaryActivate"><arg type="i" direction="in"/><arg type="i" direction="in"/></method>
    <method name="Scroll"><arg type="i" direction="in"/><arg type="s" direction="in"/></method>
    <method name="ProvideXdgActivationToken"><arg type="s" direction="in"/></method>
    <signal name="NewTitle"/>
    <signal name="NewIcon"/>
    <signal name="NewAttentionIcon"/>
    <signal name="NewOverlayIcon"/>
    <signal name="NewToolTip"/>
    <signal name="NewStatus"><arg type="s"/></signal>
    <property name="Category" type="s" access="read"/>
    <property name="Id" type="s" access="read"/>
    <property name="Title" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="WindowId" type="i" access="read"/>
    <property name="IconThemePath" type="s" access="read"/>
    <property name="IconName" type="s" access="read"/>
    <property name="IconPixmap" type="a(iiay)" access="read"/>
    <property name="OverlayIconName" type="s" access="read"/>
    <property name="OverlayIconPixmap" type="a(iiay)" access="read"/>
    <property name="AttentionIconName" type="s" access="read"/>
    <property name="AttentionIconPixmap" type="a(iiay)" access="read"/>
    <property name="AttentionMovieName" type="s" access="read"/>
    <property name="ToolTip" type="(sa(iiay)ss)" access="read"/>
    <property name="ItemIsMenu" type="b" access="read"/>
    <property name="Menu" type="o" access="read"/>
  </interface>
  <interface name="com.canonical.dbusmenu">
    <method name="GetLayout">
      <arg type="i" direction="in"/><arg type="i" direction="in"/><arg type="as" direction="in"/>
      <arg type="u" direction="out"/><arg type="(ia{sv}av)" direction="out"/>
    </method>
    <method name="GetGroupProperties">
      <arg type="ai" direction="in"/><arg type="as" direction="in"/><arg type="a(ia{sv})" direction="out"/>
    </method>
    <method name="GetProperty">
      <arg type="i" direction="in"/><arg type="s" direction="in"/><arg type="v" direction="out"/>
    </method>
    <method name="Event">
      <arg type="i" direction="in"/><arg type="s" direction="in"/><arg type="v" direction="in"/><arg type="u" direction="in"/>
    </method>
    <method name="EventGroup">
      <arg type="a(isvu)" direction="in"/><arg type="ai" direction="out"/>
    </method>
    <method name="AboutToShow"><arg type="i" direction="in"/><arg type="b" direction="out"/></method>
    <method name="AboutToShowGroup">
      <arg type="ai" direction="in"/><arg type="ai" direction="out"/><arg type="ai" direction="out"/>
    </method>
    <signal name="ItemsPropertiesUpdated"><arg type="a(ia{sv})"/><arg type="a(ias)"/></signal>
    <signal name="LayoutUpdated"><arg type="u"/><arg type="i"/></signal>
    <signal name="ItemActivationRequested"><arg type="i"/><arg type="u"/></signal>
    <property name="Version" type="u" access="read"/>
    <property name="TextDirection" type="s" access="read"/>
    <property name="Status" type="s" access="read"/>
    <property name="IconThemePath" type="as" access="read"/>
  </interface>
</node>)XML";

GDBusNodeInfo* node_info() {
    static GDBusNodeInfo* info = g_dbus_node_info_new_for_xml(XML, nullptr);
    return info;
}

// A menu item that opens no window: the click's activation token is marked used right away,
// or GNOME shows a busy cursor for ~10 s (see startup.h).
std::function<void(std::optional<std::string>)> action(std::function<void()> f) {
    return [f = std::move(f)](std::optional<std::string> token) {
        startup::complete_later(token);
        f();
    };
}

}  // namespace

Sni::Sni(Hub& hub, std::function<void(const std::string&)> failed) : hub_(hub), failed_(std::move(failed)) {
    build_menu();
    GError* err = nullptr;
    bus_ = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (!bus_) {
        std::string e = err ? err->message : "no session bus";
        g_clear_error(&err);
        reported_ = true;
        failed_(e);
        return;
    }
    on_bus(bus_);
}

Sni::~Sni() {
    if (again_id_) g_source_remove(again_id_);
    g_cancellable_cancel(cancel_);
    g_object_unref(cancel_);
    if (watch_id_) g_bus_unwatch_name(watch_id_);
    if (own_id_) g_bus_unown_name(own_id_);
    if (bus_) {
        if (sni_reg_) g_dbus_connection_unregister_object(bus_, sni_reg_);
        if (menu_reg_) g_dbus_connection_unregister_object(bus_, menu_reg_);
        g_object_unref(bus_);
    }
}

void Sni::on_bus(GDBusConnection* bus) {
    static const GDBusInterfaceVTable sni_vt = {sni_call, sni_get, nullptr, {}};
    static const GDBusInterfaceVTable menu_vt = {menu_call, menu_get, nullptr, {}};
    GError* err = nullptr;
    sni_reg_ = g_dbus_connection_register_object(bus, ITEM_PATH, g_dbus_node_info_lookup_interface(node_info(), ITEM_IFACE),
                                                 &sni_vt, this, nullptr, &err);
    if (sni_reg_) {
        menu_reg_ = g_dbus_connection_register_object(bus, MENU_PATH, g_dbus_node_info_lookup_interface(node_info(), MENU_IFACE),
                                                      &menu_vt, this, nullptr, &err);
    }
    if (!sni_reg_ || !menu_reg_) {
        std::string e = err ? err->message : "?";
        g_clear_error(&err);
        reported_ = true;
        failed_("registering the D-Bus objects: " + e);
        return;
    }
    name_ = std::format("org.kde.StatusNotifierItem-{}-1", getpid());
    own_id_ = g_bus_own_name_on_connection(bus, name_.c_str(), G_BUS_NAME_OWNER_FLAGS_NONE, nullptr, nullptr, nullptr, nullptr);
    // Register with the watcher now and whenever it (re)appears (GNOME Shell restarts, the
    // extension gets turned on).
    watch_id_ = g_bus_watch_name_on_connection(
        bus, "org.kde.StatusNotifierWatcher", G_BUS_NAME_WATCHER_FLAGS_NONE,
        [](GDBusConnection*, const char*, const char*, gpointer self) { static_cast<Sni*>(self)->register_item(); },
        [](GDBusConnection*, const char*, gpointer self) {
            auto* s = static_cast<Sni*>(self);
            if (!s->registered_once_ && !s->reported_) {
                s->reported_ = true;
                s->failed_("no StatusNotifierWatcher on the session bus");
            }
        },
        this, nullptr);
}

void Sni::register_item() {
    g_dbus_connection_call(
        bus_, "org.kde.StatusNotifierWatcher", "/StatusNotifierWatcher", "org.kde.StatusNotifierWatcher",
        "RegisterStatusNotifierItem", g_variant_new("(s)", name_.c_str()), nullptr, G_DBUS_CALL_FLAGS_NONE, -1, cancel_,
        [](GObject* src, GAsyncResult* res, gpointer self) {
            GError* e = nullptr;
            GVariant* r = g_dbus_connection_call_finish(G_DBUS_CONNECTION(src), res, &e);
            if (g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED)) {
                g_error_free(e);
                return;  // `self` may be gone
            }
            auto* s = static_cast<Sni*>(self);
            if (r) {
                g_variant_unref(r);
                s->registered_once_ = true;
            } else {
                std::string msg = e ? e->message : "?";
                g_clear_error(&e);
                if (!s->registered_once_ && !s->reported_) {
                    s->reported_ = true;
                    s->failed_("registering with the StatusNotifierWatcher: " + msg);
                }
            }
        },
        this);
}

void Sni::emit(const char* path, const char* iface, const char* signal, GVariant* params) {
    if (bus_) g_dbus_connection_emit_signal(bus_, nullptr, path, iface, signal, params, nullptr);
    else if (params) g_variant_unref(g_variant_ref_sink(params));
}

void Sni::refresh() {
    build_menu();
    revision_++;
    emit(ITEM_PATH, ITEM_IFACE, "NewIcon", nullptr);
    emit(ITEM_PATH, ITEM_IFACE, "NewToolTip", nullptr);
    emit(MENU_PATH, MENU_IFACE, "LayoutUpdated", g_variant_new("(ui)", revision_, 0));
    // GNOME's AppIndicator extension drops a NewIcon that arrives while it is still fetching
    // the previous icon, so on Stop (yellow, then grey ~20 ms later) it kept showing yellow.
    // Announce the icon once more after things settle.
    if (again_id_) g_source_remove(again_id_);
    again_id_ = g_timeout_add(250, [](gpointer self) -> gboolean {
        auto* s = static_cast<Sni*>(self);
        s->again_id_ = 0;
        s->emit(ITEM_PATH, ITEM_IFACE, "NewIcon", nullptr);
        s->emit(ITEM_PATH, ITEM_IFACE, "NewToolTip", nullptr);
        return G_SOURCE_REMOVE;
    }, this);
}

std::optional<std::string> Sni::take_token() { return std::exchange(token_, std::nullopt); }

void Sni::build_menu() {
    const Model& m = hub_.model;
    std::vector<Item> items;
    auto label = [&](std::string text) { items.push_back({.label = std::move(text), .enabled = false}); };
    auto sep = [&] { items.push_back({.separator = true}); };
    Hub* hub = &hub_;

    label(m.summary());
    std::optional<std::string> page, tv;
    if (m.status) {
        page = m.status->page;
        tv = m.status->tv;
    }
    switch (m.run.kind) {
        case Run::Stopped:
        case Run::Failed:
            items.push_back({.label = "Start", .icon = "media-playback-start", .activate = action([hub] { hub->command(Cmd::Start); })});
            break;
        case Run::Stopping: items.push_back({.label = "Stopping…", .enabled = false, .icon = "media-playback-stop", .activate = action([] {})}); break;
        default:
            items.push_back({.label = "Stop", .icon = "media-playback-stop", .activate = action([hub] { hub->command(Cmd::Stop); })});
    }
    if (m.status) {
        sep();
        const auto& s = *m.status;
        if (s.sessions.empty() && s.tv_viewers.empty()) label("Nobody connected");
        for (auto& x : s.sessions) label(std::format("📱  {}  ·  {}  ·  {}", x.remote, x.transport, ago(x.since)));
        for (auto& v : s.tv_viewers) label(std::format("📺  {}  ·  TV  ·  {}", v.ip, ago(v.since)));
        if (s.tv_running) label("TV stream encoding");
    }
    sep();
    items.push_back({.label = "Status and logs…", .icon = "utilities-terminal", .activate = [hub](std::optional<std::string> t) {
                         hub->show(std::move(t));
                     }});
    items.push_back({.label = "Open the page", .enabled = page.has_value(), .icon = "web-browser",
                     .activate = [page](std::optional<std::string> t) {
                         if (page) desktop::open_url(*page, std::move(t));
                     }});
    items.push_back({.label = "Copy the TV link", .enabled = tv.has_value(), .icon = "edit-copy", .activate = action([tv] {
                         if (tv) desktop::copy(*tv);
                     })});
    sep();
    // Settings for the server the tray starts: picking one restarts it (the saved screen-share
    // permission means no new dialog).
    const Settings& set = m.settings;
    auto works = [&](const char* name) {
        for (auto& e : m.encoders)
            if (e.name == name) return e.error.empty();
        return true;  // not known yet (no server ran): don't grey it out
    };
    auto pick = [hub](std::function<void(Settings&)> f) {
        return action([hub, f = std::move(f)] { hub->change_settings(f); });
    };
    std::string in_use = m.status && m.status->encoder ? *m.status->encoder : "";
    std::string label_now = in_use == "nvenc" ? "NVENC" : in_use == "vaapi" ? "VAAPI" : in_use == "x264" ? "x264" : "";
    int menu = int(items.size());
    items.push_back({.label = label_now.empty() ? "Encoder" : "Encoder: " + label_now, .icon = "video-display"});
    struct Enc {
        const char* name;
        const char* label;
    };
    for (auto [name, text] : {Enc{"auto", "Automatic (NVENC, else x264)"}, Enc{"nvenc", "Hardware: NVENC (NVIDIA)"},
                              Enc{"vaapi", "Hardware: VAAPI (Intel/AMD)"}, Enc{"x264", "Software: x264"}}) {
        bool ok = std::string(name) == "auto" || works(name);
        items.push_back({.label = ok ? text : std::string(text) + " — not available", .enabled = ok, .check = set.encoder == name,
                         .radio = true, .parent = menu, .activate = pick([name](Settings& s) { s.encoder = name; })});
    }
    menu = int(items.size());
    items.push_back({.label = std::format("Phone bitrate: {} Mbit/s", set.bitrate / 1'000'000.0), .icon = "network-wireless"});
    struct Rate {
        uint32_t bps;
        const char* label;
    };
    for (auto [bps, text] : {Rate{8'000'000, "8 Mbit/s (weak Wi-Fi)"}, Rate{16'000'000, "16 Mbit/s"}, Rate{25'000'000, "25 Mbit/s"}}) {
        items.push_back({.label = text, .check = set.bitrate == bps, .radio = true, .parent = menu,
                         .activate = pick([bps](Settings& s) { s.bitrate = bps; })});
    }
    sep();
    items.push_back({.label = "Start at login", .check = desktop::autostart_enabled(), .activate = [hub](std::optional<std::string> t) {
                         startup::complete_later(t);
                         bool on = !desktop::autostart_enabled();
                         try {
                             desktop::set_autostart(on);
                             hub->note(std::format("start at login {}", on ? "on" : "off"));
                         } catch (const std::exception& e) {
                             hub->note(std::format("start at login: {}", e.what()));
                         }
                         // The checkmark changed.
                         for (auto& cb : hub->on_changed) cb();
                     }});
    items.push_back({.label = "Quit", .icon = "application-exit", .activate = action([hub] { hub->command(Cmd::Quit); })});
    // An id is never reused for something else: GNOME's AppIndicator extension keeps what it
    // learned about an id (label, icon, enabled, separator) across layout updates, so a reused
    // id showed the old item's look (a greyed-out Quit, separators as items). An item that is
    // unchanged at the same place keeps its id, so a click on a menu fetched earlier still works.
    auto same = [](const Item& a, const Item& b) {
        return a.label == b.label && a.enabled == b.enabled && a.separator == b.separator && a.icon == b.icon && a.check == b.check &&
               a.radio == b.radio && a.parent == b.parent;
    };
    for (size_t i = 0; i < items.size(); i++) {
        items[i].id = i < items_.size() && same(items[i], items_[i]) ? items_[i].id : next_id_++;
    }
    items_ = std::move(items);
}

GVariant* Sni::pixmaps() const {
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a(iiay)"));
    for (auto& p : icon::render_all(hub_.model.color(), hub_.model.viewers())) {
        GVariant* bytes = g_variant_new_fixed_array(G_VARIANT_TYPE_BYTE, p.argb.data(), p.argb.size(), 1);
        g_variant_builder_add(&b, "(ii@ay)", p.width, p.height, bytes);
    }
    return g_variant_builder_end(&b);
}

GVariant* Sni::tooltip() const {
    GVariantBuilder icons;
    g_variant_builder_init(&icons, G_VARIANT_TYPE("a(iiay)"));
    return g_variant_new("(sa(iiay)ss)", "", &icons, "LocalDesk", hub_.model.summary().c_str());
}

void Sni::sni_call(GDBusConnection*, const char*, const char*, const char*, const char* method, GVariant* params,
                   GDBusMethodInvocation* inv, gpointer self) {
    auto* s = static_cast<Sni*>(self);
    std::string m = method;
    if (m == "ProvideXdgActivationToken") {
        const char* t = nullptr;
        g_variant_get(params, "(&s)", &t);
        s->token_ = t;
    } else if (m == "Activate") {
        // Double click (GNOME's AppIndicator host): the window.
        s->hub_.show(s->take_token());
    }
    // ContextMenu, SecondaryActivate, Scroll: nothing.
    g_dbus_method_invocation_return_value(inv, nullptr);
}

GVariant* Sni::sni_get(GDBusConnection*, const char*, const char*, const char*, const char* prop, GError**, gpointer self) {
    auto* s = static_cast<Sni*>(self);
    std::string p = prop;
    auto empty_pixmaps = [] { return g_variant_new_array(G_VARIANT_TYPE("(iiay)"), nullptr, 0); };
    if (p == "Category") return g_variant_new_string("ApplicationStatus");
    if (p == "Id") return g_variant_new_string("localdesk");
    if (p == "Title") return g_variant_new_string("LocalDesk");
    if (p == "Status") return g_variant_new_string("Active");
    if (p == "WindowId") return g_variant_new_int32(0);
    if (p == "IconPixmap") return s->pixmaps();
    if (p == "OverlayIconPixmap" || p == "AttentionIconPixmap") return empty_pixmaps();
    if (p == "ToolTip") return s->tooltip();
    if (p == "ItemIsMenu") return g_variant_new_boolean(FALSE);
    if (p == "Menu") return g_variant_new_object_path(MENU_PATH);
    return g_variant_new_string("");  // the *Name properties and IconThemePath
}

GVariant* Sni::item_props(const Item& it) const {
    int index = int(&it - items_.data());
    bool submenu = std::any_of(items_.begin(), items_.end(), [&](const Item& x) { return x.parent == index; });
    GVariantBuilder b;
    g_variant_builder_init(&b, G_VARIANT_TYPE("a{sv}"));
    if (it.separator) {
        g_variant_builder_add(&b, "{sv}", "type", g_variant_new_string("separator"));
    } else {
        g_variant_builder_add(&b, "{sv}", "label", g_variant_new_string(it.label.c_str()));
        if (!it.enabled) g_variant_builder_add(&b, "{sv}", "enabled", g_variant_new_boolean(FALSE));
        if (!it.icon.empty()) g_variant_builder_add(&b, "{sv}", "icon-name", g_variant_new_string(it.icon.c_str()));
        if (submenu) g_variant_builder_add(&b, "{sv}", "children-display", g_variant_new_string("submenu"));
        if (it.check) {
            g_variant_builder_add(&b, "{sv}", "toggle-type", g_variant_new_string(it.radio ? "radio" : "checkmark"));
            g_variant_builder_add(&b, "{sv}", "toggle-state", g_variant_new_int32(*it.check ? 1 : 0));
        }
    }
    return g_variant_builder_end(&b);
}

GVariant* Sni::node(int index) const {
    GVariantBuilder kids;
    g_variant_builder_init(&kids, G_VARIANT_TYPE("av"));
    for (size_t i = 0; i < items_.size(); i++) {
        if (items_[i].parent == index) g_variant_builder_add(&kids, "v", node(int(i)));
    }
    if (index < 0) {
        GVariantBuilder root;
        g_variant_builder_init(&root, G_VARIANT_TYPE("a{sv}"));
        g_variant_builder_add(&root, "{sv}", "children-display", g_variant_new_string("submenu"));
        return g_variant_new("(ia{sv}av)", 0, &root, &kids);
    }
    const Item& it = items_[size_t(index)];
    GVariant* props = item_props(it);
    return g_variant_new("(i@a{sv}av)", it.id, props, &kids);
}

GVariant* Sni::layout() const { return node(-1); }

const Sni::Item* Sni::find(int32_t id) const {
    for (auto& it : items_) {
        if (it.id == id) return &it;
    }
    return nullptr;
}

void Sni::menu_call(GDBusConnection*, const char*, const char*, const char*, const char* method, GVariant* params,
                    GDBusMethodInvocation* inv, gpointer self) {
    auto* s = static_cast<Sni*>(self);
    std::string m = method;
    if (m == "GetLayout") {
        // Rebuilt on each fetch, so ages ("3 min") stay current.
        s->build_menu();
        return g_dbus_method_invocation_return_value(inv, g_variant_new("(u@(ia{sv}av))", s->revision_, s->layout()));
    }
    if (m == "GetGroupProperties") {
        GVariantIter* ids = nullptr;
        g_variant_get(params, "(ai@as)", &ids, nullptr);
        GVariantBuilder b;
        g_variant_builder_init(&b, G_VARIANT_TYPE("a(ia{sv})"));
        int32_t id;
        while (g_variant_iter_next(ids, "i", &id)) {
            if (auto* it = s->find(id)) g_variant_builder_add(&b, "(i@a{sv})", id, s->item_props(*it));
        }
        g_variant_iter_free(ids);
        return g_dbus_method_invocation_return_value(inv, g_variant_new("(a(ia{sv}))", &b));
    }
    if (m == "GetProperty") {
        int32_t id;
        const char* name;
        g_variant_get(params, "(i&s)", &id, &name);
        if (auto* it = s->find(id)) {
            GVariant* props = s->item_props(*it);
            GVariant* v = g_variant_lookup_value(props, name, nullptr);
            g_variant_unref(g_variant_ref_sink(props));
            if (v) return g_dbus_method_invocation_return_value(inv, g_variant_new("(v)", v));
        }
        return g_dbus_method_invocation_return_dbus_error(inv, "com.canonical.dbusmenu.Error", "no such property");
    }
    auto event = [&](int32_t id, const char* what) {
        auto* found = s->find(id);
        if (std::string(what) != "clicked" || !found) return;
        // Copy: the action may rebuild the menu.
        Item it = *found;
        if (it.enabled && it.activate) it.activate(s->take_token());
    };
    if (m == "Event") {
        int32_t id;
        const char* what;
        g_variant_get(params, "(i&svu)", &id, &what, nullptr, nullptr);
        g_dbus_method_invocation_return_value(inv, nullptr);
        return event(id, what);
    }
    if (m == "EventGroup") {
        GVariantIter* evs = nullptr;
        g_variant_get(params, "(a(isvu))", &evs);
        std::vector<std::pair<int32_t, std::string>> list;
        int32_t id;
        const char* what;
        GVariant* data;
        guint32 ts;
        while (g_variant_iter_next(evs, "(i&svu)", &id, &what, &data, &ts)) {
            list.emplace_back(id, what);
            g_variant_unref(data);
        }
        g_variant_iter_free(evs);
        g_dbus_method_invocation_return_value(inv, g_variant_new("(@ai)", g_variant_new_array(G_VARIANT_TYPE_INT32, nullptr, 0)));
        for (auto& [i, w] : list) event(i, w.c_str());
        return;
    }
    if (m == "AboutToShow") {
        return g_dbus_method_invocation_return_value(inv, g_variant_new("(b)", FALSE));
    }
    if (m == "AboutToShowGroup") {
        GVariant* none = g_variant_new_array(G_VARIANT_TYPE_INT32, nullptr, 0);
        GVariant* none2 = g_variant_new_array(G_VARIANT_TYPE_INT32, nullptr, 0);
        return g_dbus_method_invocation_return_value(inv, g_variant_new("(@ai@ai)", none, none2));
    }
    g_dbus_method_invocation_return_dbus_error(inv, "org.freedesktop.DBus.Error.UnknownMethod", method);
}

GVariant* Sni::menu_get(GDBusConnection*, const char*, const char*, const char*, const char* prop, GError**, gpointer) {
    std::string p = prop;
    if (p == "Version") return g_variant_new_uint32(3);
    if (p == "TextDirection") return g_variant_new_string("ltr");
    if (p == "Status") return g_variant_new_string("normal");
    return g_variant_new_strv(nullptr, 0);  // IconThemePath
}

}  // namespace ld::tray
