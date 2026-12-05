// "Status and logs": who's connected, the links, Start/Stop, the server's settings (encoder,
// phone bitrate) and the live log. Created on first use; closing it only hides it.
#pragma once

#include <gtk/gtk.h>

#include <optional>
#include <string>
#include <vector>

#include "tray/hub.h"

namespace ld::tray {

class Window {
public:
    Window(GtkApplication* app, Hub& hub);
    ~Window();
    GtkWidget* widget() const { return win_; }
    // Shows the window; `token` is the XDG activation token of the click (Wayland only raises a
    // window that presents one, and GNOME's busy cursor stops when it's used).
    void present(const std::optional<std::string>& token);
    void refresh();
    // Appends a log line, following the end if the view was at the end.
    void append(const std::string& line);

private:
    void insert(const std::string& line);
    // One toggle per setting value, in a linked row of toggles; a click changes the settings.
    struct Choice {
        GtkWidget* button;
        std::string encoder;   // for an encoder button
        uint32_t bitrate = 0;  // for a bitrate button
    };
    void add_choices(GtkGrid* grid, int row, const char* name, std::vector<Choice> choices, GtkWidget* extra);
    void sync_settings();

    Hub& hub_;
    GtkWidget *win_, *dot_, *summary_, *toggle_, *page_, *tv_, *people_, *view_, *scroll_;
    GtkTextMark* end_;
    guint timer_ = 0;
    std::vector<Choice> choices_;
    GtkWidget* in_use_ = nullptr;  // "in use: NVENC"
    bool follow_ = true;           // the log view follows new lines
    bool syncing_ = false;         // refresh() setting the toggles: not a click
};

}  // namespace ld::tray
