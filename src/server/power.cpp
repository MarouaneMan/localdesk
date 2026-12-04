#include "server/power.h"

#include <gio/gio.h>

#include "common/log.h"

namespace ld::server {

void suspend() {
    constexpr const char* TARGET = "localdesk::power";
    GError* err = nullptr;
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SYSTEM, nullptr, &err);
    if (!bus) {
        log::error(TARGET, "suspend failed: {}", err ? err->message : "no system bus");
        g_clear_error(&err);
        return;
    }
    log::info(TARGET, "suspending the PC");
    // interactive = false: fail instead of waiting for a password prompt nobody will see.
    GVariant* r = g_dbus_connection_call_sync(bus, "org.freedesktop.login1", "/org/freedesktop/login1",
                                              "org.freedesktop.login1.Manager", "Suspend", g_variant_new("(b)", FALSE),
                                              nullptr, G_DBUS_CALL_FLAGS_NONE, -1, nullptr, &err);
    if (r) {
        g_variant_unref(r);
    } else {
        log::error(TARGET, "suspend failed: {}", err ? err->message : "?");
        g_clear_error(&err);
    }
    g_object_unref(bus);
}

}  // namespace ld::server
