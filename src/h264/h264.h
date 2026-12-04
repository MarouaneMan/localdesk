// Splits an Annex B H.264 byte stream into frames (access units).
#pragma once

#include <cstdint>
#include <span>
#include <vector>

namespace ld::h264 {

struct Frame {
    std::vector<uint8_t> data;
    bool key = false;
};

// Each frame starts at an AUD (NAL type 9); an IDR slice (type 5) makes it a keyframe.
std::vector<Frame> split_frames(std::span<const uint8_t> b);

}  // namespace ld::h264
