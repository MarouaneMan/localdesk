// Desktop integration: the app-grid entry, start at login, opening URLs, the clipboard.
#pragma once

#include <optional>
#include <string>

namespace ld::tray::desktop {

inline constexpr const char* APP_ID = "dev.localdesk.Tray";

// Writes (or refreshes, if the binary moved) the app-grid entry, so the tray can be found in
// Activities. Throws on failure.
void install_app_entry();
bool autostart_enabled();
void set_autostart(bool on);
// Opens `url` in the default app; `token` (XDG activation) lets that app come to the front and
// ends GNOME's busy cursor for the click.
void open_url(const std::string& url, std::optional<std::string> token);
// Copies with wl-copy (Wayland: a tray menu has no focused window for GTK's clipboard).
void copy(const std::string& text);

}  // namespace ld::tray::desktop
