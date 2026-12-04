#pragma once

#include <gtk/gtk.h>

#include <string>

#include "tray/hub.h"

namespace ld::tray {

// Fills the model with sample data, shows the window, renders it to `out` and quits.
void screenshot(GtkApplication* app, Hub& hub, const std::string& out);

}  // namespace ld::tray
