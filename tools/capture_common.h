// Shared bits of the capture tools: Ctrl+C, CPU time, PNG output.
#pragma once

#include <gdk-pixbuf/gdk-pixbuf.h>
#include <signal.h>

#include <atomic>
#include <cstdio>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

#include "common/util.h"
#include "video/gpu_slots.h"

namespace tools {

inline std::atomic<bool> interrupted{false};

inline void on_ctrl_c() {
    signal(SIGINT, [](int) { interrupted = true; });
}

// User + system CPU time of this process, from /proc/self/stat (clock ticks of 1/100 s).
inline std::optional<double> cpu_seconds() {
    std::ifstream f("/proc/self/stat");
    std::string stat((std::istreambuf_iterator<char>(f)), {});
    auto close = stat.rfind(')');
    if (close == std::string::npos) return std::nullopt;
    std::istringstream rest(stat.substr(close + 2));
    std::vector<std::string> fields{std::istream_iterator<std::string>(rest), {}};
    if (fields.size() < 13) return std::nullopt;
    return (std::stod(fields[11]) + std::stod(fields[12])) / 100.0;
}

// Debug only: CPU copy of a frame in a GPU slot (R, G, B, x bytes). NVENC path only.
inline void save_png(const ld::video::Picture& picture, const std::string& path) {
    auto* gp = dynamic_cast<const ld::video::GpuPicture*>(&picture);
    if (!gp) ld::fail("--png works with the nvenc encoder only");
    const auto& frame = gp->frame();
    uint32_t w = frame.width(), h = frame.height();
    auto rgbx = frame.download();
    std::vector<uint8_t> rgb;
    rgb.reserve(size_t(w) * h * 3);
    for (size_t i = 0; i + 3 < rgbx.size(); i += 4) rgb.insert(rgb.end(), {rgbx[i], rgbx[i + 1], rgbx[i + 2]});
    GdkPixbuf* pb = gdk_pixbuf_new_from_data(rgb.data(), GDK_COLORSPACE_RGB, FALSE, 8, int(w), int(h), int(w * 3), nullptr, nullptr);
    GError* err = nullptr;
    bool ok = gdk_pixbuf_save(pb, path.c_str(), "png", &err, nullptr);
    g_object_unref(pb);
    if (!ok) {
        std::string e = err ? err->message : "?";
        g_clear_error(&err);
        ld::fail("writing " + path + ": " + e);
    }
    printf("png: wrote %s (%ux%u)\n", path.c_str(), w, h);
}

}  // namespace tools
