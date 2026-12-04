// The tray icon, drawn at runtime: a monitor in the state's color, with a white badge holding
// the viewer count. ARGB32, network byte order (what StatusNotifierItem wants), 4×4
// supersampled.
#pragma once

#include <array>
#include <cstdint>
#include <vector>

namespace ld::tray::icon {

struct Rgb {
    uint8_t r, g, b;
    bool operator==(const Rgb&) const = default;
};

inline constexpr Rgb GREY{0x9a, 0x99, 0x96};
inline constexpr Rgb YELLOW{0xf6, 0xd3, 0x2d};
inline constexpr Rgb GREEN{0x33, 0xd1, 0x7a};
inline constexpr Rgb BLUE{0x62, 0xa0, 0xea};
inline constexpr Rgb ORANGE{0xff, 0xa3, 0x48};
inline constexpr Rgb RED{0xed, 0x33, 0x3b};
inline constexpr Rgb WHITE{0xff, 0xff, 0xff};
inline constexpr Rgb INK{0x24, 0x1f, 0x31};

// Sizes offered; the panel picks the closest (22–32 px on GNOME, double on HiDPI).
inline constexpr std::array<uint32_t, 4> SIZES{22, 32, 44, 64};

struct Pixmap {
    int width, height;
    std::vector<uint8_t> argb;
};

Pixmap render(uint32_t size, Rgb color, uint32_t badge);
std::vector<Pixmap> render_all(Rgb color, uint32_t badge);

}  // namespace ld::tray::icon
