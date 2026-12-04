#include "h264/h264.h"

#include <optional>
#include <utility>

namespace ld::h264 {
namespace {

// Every NAL unit: (start of its start code, first byte after the start code).
std::vector<std::pair<size_t, size_t>> nal_starts(std::span<const uint8_t> b) {
    std::vector<std::pair<size_t, size_t>> v;
    size_t i = 0;
    while (i + 3 < b.size()) {
        if (b[i] == 0 && b[i + 1] == 0 && b[i + 2] == 1) {
            // Include the 4th zero of a 00 00 00 01 start code.
            size_t sc = i > 0 && b[i - 1] == 0 ? i - 1 : i;
            v.emplace_back(sc, i + 3);
            i += 3;
        } else {
            i++;
        }
    }
    return v;
}

}  // namespace

std::vector<Frame> split_frames(std::span<const uint8_t> b) {
    std::vector<Frame> frames;
    std::optional<size_t> cur;
    bool key = false;
    for (auto [sc, p] : nal_starts(b)) {
        uint8_t type = b[p] & 0x1F;
        if (type == 9) {
            if (cur) frames.push_back({{b.begin() + *cur, b.begin() + sc}, key});
            cur = sc;
            key = false;
        }
        if (type == 5) key = true;  // IDR slice = keyframe
    }
    if (cur) frames.push_back({{b.begin() + *cur, b.end()}, key});
    return frames;
}

}  // namespace ld::h264
