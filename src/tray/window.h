// "Status and logs": who's connected, the links, Start/Stop, and the live log. Created on first
// use; closing it only hides it.
#pragma once

#include <gtk/gtk.h>

#include <optional>
#include <string>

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

    Hub& hub_;
    GtkWidget *win_, *dot_, *summary_, *toggle_, *page_, *tv_, *people_, *view_, *scroll_;
    GtkTextMark* end_;
    guint timer_ = 0;
};

}  // namespace ld::tray
