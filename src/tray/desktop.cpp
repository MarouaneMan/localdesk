#include "tray/desktop.h"

#include <gio/gio.h>

#include <filesystem>
#include <format>

#include "common/util.h"

namespace ld::tray::desktop {
namespace {

std::filesystem::path autostart_path() { return xdg_dir("XDG_CONFIG_HOME", ".config") / "autostart" / std::format("{}.desktop", APP_ID); }

std::filesystem::path exe() {
    std::error_code ec;
    auto p = std::filesystem::read_symlink("/proc/self/exe", ec);
    return ec ? std::filesystem::path("localdesk-tray") : p;
}

// The app-grid entry opens the window; the login one (`at_login`) starts in the top bar only.
std::string entry(bool at_login = false) {
    return std::format(
        "[Desktop Entry]\nType=Application\nName=LocalDesk\nComment=Stream this screen to the phone and the TV\n"
        "Exec={}{}\nIcon=video-display\nTerminal=false\nCategories=Network;RemoteAccess;\nStartupNotify=false\n",
        exe().string(), at_login ? " --background" : "");
}

// Runs argv in the background with stdout/stderr discarded; `stdin_text` is written to its
// stdin if given.
void spawn(std::initializer_list<const char*> argv, const char* env_name, const std::optional<std::string>& env_value,
           const std::optional<std::string>& stdin_text) {
    auto flags = GSubprocessFlags(G_SUBPROCESS_FLAGS_STDOUT_SILENCE | G_SUBPROCESS_FLAGS_STDERR_SILENCE |
                                  (stdin_text ? G_SUBPROCESS_FLAGS_STDIN_PIPE : 0));
    GSubprocessLauncher* l = g_subprocess_launcher_new(flags);
    if (env_name && env_value) g_subprocess_launcher_setenv(l, env_name, env_value->c_str(), TRUE);
    std::vector<const char*> args(argv);
    args.push_back(nullptr);
    GSubprocess* p = g_subprocess_launcher_spawnv(l, args.data(), nullptr);
    g_object_unref(l);
    if (!p) return;
    if (stdin_text) {
        GBytes* b = g_bytes_new(stdin_text->data(), stdin_text->size());
        // Writes stdin, closes it and reaps the child.
        g_subprocess_communicate_async(p, b, nullptr, [](GObject* src, GAsyncResult* res, gpointer) {
            g_subprocess_communicate_finish(G_SUBPROCESS(src), res, nullptr, nullptr, nullptr);
            g_object_unref(src);
        }, nullptr);
        g_bytes_unref(b);
    } else {
        g_subprocess_wait_async(p, nullptr, [](GObject* src, GAsyncResult*, gpointer) { g_object_unref(src); }, nullptr);
    }
}

}  // namespace

void install_app_entry() {
    // Installed from the .deb: the package provides the entry already.
    if (exe().string().starts_with("/usr/")) {
        if (autostart_enabled()) write_file(autostart_path(), entry(true));
        return;
    }
    auto dir = xdg_dir("XDG_DATA_HOME", ".local/share") / "applications";
    std::filesystem::create_directories(dir);
    auto path = dir / std::format("{}.desktop", APP_ID);
    auto want = entry();
    std::string have;
    try {
        have = read_file(path);
    } catch (...) {
    }
    if (have != want) write_file(path, want);
    // Keep an enabled autostart entry pointing at this binary too.
    if (autostart_enabled()) write_file(autostart_path(), entry(true));
}

bool autostart_enabled() { return std::filesystem::exists(autostart_path()); }

void set_autostart(bool on) {
    auto path = autostart_path();
    if (on) {
        std::filesystem::create_directories(path.parent_path());
        write_file(path, entry(true));
    } else {
        std::filesystem::remove(path);
    }
}

void open_url(const std::string& url, std::optional<std::string> token) {
    spawn({"xdg-open", url.c_str()}, "XDG_ACTIVATION_TOKEN", token, std::nullopt);
}

void copy(const std::string& text) { spawn({"wl-copy"}, nullptr, std::nullopt, text); }

}  // namespace ld::tray::desktop
