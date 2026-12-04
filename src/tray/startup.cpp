#include "tray/startup.h"

#include <wayland-client.h>

#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <thread>

#include "gtk-shell-client-protocol.h"

namespace ld::tray::startup {
namespace {

struct State {
    gtk_shell1* shell = nullptr;
};

void global(void* data, wl_registry* registry, uint32_t name, const char* interface, uint32_t) {
    auto* st = static_cast<State*>(data);
    if (std::strcmp(interface, "gtk_shell1") == 0 && !st->shell) {
        st->shell = static_cast<gtk_shell1*>(wl_registry_bind(registry, name, &gtk_shell1_interface, 1));
    }
}

void global_remove(void*, wl_registry*, uint32_t) {}

const wl_registry_listener LISTENER = {global, global_remove};

}  // namespace

void complete(const std::string& token) {
    wl_display* d = wl_display_connect(nullptr);
    if (!d) throw std::runtime_error("wayland: can't connect to the compositor");
    State st;
    wl_registry* reg = wl_display_get_registry(d);
    wl_registry_add_listener(reg, &LISTENER, &st);
    bool ok = wl_display_roundtrip(d) >= 0;
    std::string err;
    if (!ok) err = "wayland: roundtrip failed";
    else if (!st.shell) err = "the compositor has no gtk_shell1";
    else {
        gtk_shell1_set_startup_id(st.shell, token.c_str());
        if (wl_display_roundtrip(d) < 0) err = "wayland: roundtrip failed";
    }
    if (st.shell) gtk_shell1_destroy(st.shell);
    wl_registry_destroy(reg);
    wl_display_disconnect(d);
    if (!err.empty()) throw std::runtime_error(err);
}

void complete_later(const std::optional<std::string>& token) {
    if (!token) return;
    std::thread([t = *token] {
        try {
            complete(t);
        } catch (const std::exception& e) {
            fprintf(stderr, "localdesk-tray: ending the busy cursor: %s\n", e.what());
        }
    }).detach();
}

}  // namespace ld::tray::startup
