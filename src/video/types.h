// What every encoder produces and takes, apart from the frame stores (video.h), so gpu/ can
// use them without including video.h.
#pragma once

#include <cstdint>

#include "common/util.h"

namespace ld::video {

// One encoded frame.
struct Packet {
    Bytes data;  // Annex B access unit (AUD first; SPS/PPS before the IDR of a keyframe)
    bool keyframe = false;
    double encode_ms = 0;  // upload + encode + bitstream read
};

// How an Encoder spends bits.
struct EncoderConfig {
    // Interactive streaming: CBR at `bitrate` bit/s with a one-frame VBV at a nominal 60 fps,
    // tuned for latency (NVENC P4 ultra-low-latency, x264 veryfast zerolatency, one reference).
    static EncoderConfig low_latency(uint32_t bitrate) { return {bitrate, 0, 0, 60}; }
    // Watching (HLS): constant quality `cq` (1 to 51, lower is better: NVENC cq, x264 crf,
    // VAAPI quality), never above max_bitrate bit/s, rate control planned for `fps`.
    static EncoderConfig quality(uint32_t cq, uint32_t max_bitrate, uint32_t fps) { return {0, max_bitrate, cq, fps}; }

    uint32_t bitrate, max_bitrate, cq, fps;
};

}  // namespace ld::video
