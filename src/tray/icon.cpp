#include "tray/icon.h"

#include <algorithm>
#include <cmath>
#include <functional>

namespace ld::tray::icon {
namespace {

bool rounded_rect(float x, float y, float x0, float y0, float x1, float y1, float r) {
    if (x < x0 || x > x1 || y < y0 || y > y1) return false;
    // max/min, not clamp: rounding can put x0 + r a hair above x1 - r for a tight shape.
    float cx = std::min(std::max(x, x0 + r), x1 - r);
    float cy = std::min(std::max(y, y0 + r), y1 - r);
    return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r;
}

// 3×5 bitmap digits 0–9 and "+" (10); each row is 3 bits, left = 0b100.
bool glyph(uint8_t c, int col, int row) {
    static constexpr uint8_t FONT[11][5] = {
        {0b111, 0b101, 0b101, 0b101, 0b111}, {0b010, 0b110, 0b010, 0b010, 0b111}, {0b111, 0b001, 0b111, 0b100, 0b111},
        {0b111, 0b001, 0b111, 0b001, 0b111}, {0b101, 0b101, 0b111, 0b001, 0b001}, {0b111, 0b100, 0b111, 0b001, 0b111},
        {0b111, 0b100, 0b111, 0b101, 0b111}, {0b111, 0b001, 0b010, 0b010, 0b010}, {0b111, 0b101, 0b111, 0b101, 0b111},
        {0b111, 0b101, 0b111, 0b001, 0b111}, {0b000, 0b010, 0b111, 0b010, 0b000},
    };
    return FONT[c][row] & (0b100 >> col);
}

// A shape in unit coordinates (0..1 across the icon): is (x, y) inside?
using Shape = std::function<bool(float, float)>;

}  // namespace

Pixmap render(uint32_t size, Rgb color, uint32_t badge) {
    std::vector<std::pair<Rgb, Shape>> layers = {
        // Screen: rounded rectangle; stand: neck + foot.
        {color, [](float x, float y) { return rounded_rect(x, y, 0.06f, 0.14f, 0.94f, 0.70f, 0.08f); }},
        {color, [](float x, float y) { return x >= 0.43f && x < 0.57f && y >= 0.68f && y < 0.82f; }},
        {color, [](float x, float y) { return rounded_rect(x, y, 0.28f, 0.80f, 0.72f, 0.88f, 0.04f); }},
    };
    if (badge > 0) {
        constexpr float cx = 0.735f, cy = 0.265f, r = 0.225f;
        // A dark ring separates the badge from the screen.
        layers.push_back({INK, [=](float x, float y) {
                              float d = r + 0.035f;
                              return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= d * d;
                          }});
        layers.push_back({WHITE, [=](float x, float y) { return (x - cx) * (x - cx) + (y - cy) * (y - cy) <= r * r; }});
        std::vector<uint8_t> text = badge > 9 ? std::vector<uint8_t>{9, 10} : std::vector<uint8_t>{uint8_t(badge)};
        // Glyphs are 3×5 cells; the text block is centered in the badge.
        constexpr float cell = 0.056f;
        float width = (float(text.size()) * 4.0f - 1.0f) * cell;
        float x0 = cx - width / 2.0f, y0 = cy - 2.5f * cell;
        layers.push_back({INK, [=](float x, float y) {
                              float gx = (x - x0) / cell, gy = (y - y0) / cell;
                              if (gx < 0 || gy < 0 || gy >= 5) return false;
                              size_t i = size_t(gx / 4.0f);
                              int col = int(gx) % 4;
                              return i < text.size() && col < 3 && glyph(text[i], col, int(gy));
                          }});
    }

    constexpr uint32_t SS = 4;
    Pixmap p{int(size), int(size), {}};
    p.argb.reserve(size_t(size) * size * 4);
    for (uint32_t py = 0; py < size; py++) {
        for (uint32_t px = 0; px < size; px++) {
            // Accumulate color over the subsamples, painting layers in order.
            float a = 0, r = 0, g = 0, b = 0;
            for (uint32_t sy = 0; sy < SS; sy++) {
                for (uint32_t sx = 0; sx < SS; sx++) {
                    float x = (float(px) + (float(sx) + 0.5f) / SS) / float(size);
                    float y = (float(py) + (float(sy) + 0.5f) / SS) / float(size);
                    for (auto it = layers.rbegin(); it != layers.rend(); ++it) {
                        if (it->second(x, y)) {
                            a += 1;
                            r += it->first.r;
                            g += it->first.g;
                            b += it->first.b;
                            break;
                        }
                    }
                }
            }
            if (a == 0) {
                p.argb.insert(p.argb.end(), {0, 0, 0, 0});
            } else {
                constexpr float n = SS * SS;
                p.argb.insert(p.argb.end(), {uint8_t(std::round(a / n * 255.0f)), uint8_t(r / a), uint8_t(g / a), uint8_t(b / a)});
            }
        }
    }
    return p;
}

std::vector<Pixmap> render_all(Rgb color, uint32_t badge) {
    std::vector<Pixmap> out;
    for (auto s : SIZES) out.push_back(render(s, color, badge));
    return out;
}

}  // namespace ld::tray::icon
