// Ends GNOME's busy cursor for a tray click that opens no window.
//
// The AppIndicator extension hands us an XDG activation token for every click (double click,
// each menu item) and GNOME shows a busy cursor until it's used, which normally happens when a
// window presents it. For Start, Stop, Copy, Quit nothing does, so the cursor spins until
// GNOME's timeout (~10 s). gtk_shell1.set_startup_id marks the startup done without a window
// (what GTK 3 did). Its own short Wayland connection, separate from GTK's.
#pragma once

#include <optional>
#include <string>

namespace ld::tray::startup {

// Marks `token`'s startup complete. Throws on failure (which only means the cursor spins a
// while longer).
void complete(const std::string& token);
// complete() in the background, if there's a token.
void complete_later(const std::optional<std::string>& token);

}  // namespace ld::tray::startup
