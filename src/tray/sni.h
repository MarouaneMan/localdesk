// The top-bar icon and its menu: a StatusNotifierItem with a com.canonical.dbusmenu menu, on
// the session bus (GNOME shows it through the AppIndicator extension).
#pragma once

#include <gio/gio.h>

#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "tray/hub.h"

namespace ld::tray {

class Sni {
public:
    // `failed` is called (once) if the icon can't be shown: no session bus or no host.
    Sni(Hub& hub, std::function<void(const std::string&)> failed);
    ~Sni();
    // The model changed: new icon, tooltip and menu.
    void refresh();

    struct Item {
        int32_t id = 0;
        std::string label;
        bool enabled = true;
        bool separator = false;
        std::string icon;
        std::optional<bool> check;  // a checkmark item, or radio item with `radio`
        bool radio = false;
        int parent = -1;  // index of the submenu item it's in; -1: the top level
        // Gets the click's XDG activation token, if any.
        std::function<void(std::optional<std::string>)> activate;
    };

private:
    void build_menu();
    void on_bus(GDBusConnection* bus);
    void register_item();
    void emit(const char* path, const char* iface, const char* signal, GVariant* params);
    std::optional<std::string> take_token();

    static void sni_call(GDBusConnection*, const char*, const char*, const char*, const char* method, GVariant* params,
                         GDBusMethodInvocation* inv, gpointer self);
    static GVariant* sni_get(GDBusConnection*, const char*, const char*, const char*, const char* prop, GError** err,
                             gpointer self);
    static void menu_call(GDBusConnection*, const char*, const char*, const char*, const char* method, GVariant* params,
                          GDBusMethodInvocation* inv, gpointer self);
    static GVariant* menu_get(GDBusConnection*, const char*, const char*, const char*, const char* prop, GError** err,
                              gpointer self);
    GVariant* item_props(const Item& it) const;  // `it` is in items_
    GVariant* layout() const;
    GVariant* node(int index) const;  // an item and its children; -1: the root
    GVariant* pixmaps() const;
    GVariant* tooltip() const;

    Hub& hub_;
    std::function<void(const std::string&)> failed_;
    GDBusConnection* bus_ = nullptr;
    GCancellable* cancel_ = g_cancellable_new();  // pending calls back into this object
    std::string name_;
    guint own_id_ = 0, watch_id_ = 0, sni_reg_ = 0, menu_reg_ = 0;
    uint32_t revision_ = 1;
    guint again_id_ = 0;  // timer that announces the icon once more
    std::vector<Item> items_;  // id 0 is the root
    int32_t next_id_ = 1;
    const Item* find(int32_t id) const;
    std::optional<std::string> token_;
    bool registered_once_ = false, reported_ = false;
};

}  // namespace ld::tray
