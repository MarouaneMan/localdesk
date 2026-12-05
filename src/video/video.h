// Captured frames and H.264 encoders, whatever does the work.
//
// Two paths, chosen once at startup (video::choose):
// - NVENC: DMA-BUF → GL → CUDA slots → NVENC, all on the NVIDIA GPU (gpu/).
// - FFmpeg (no NVIDIA): PipeWire buffers in memory → swscale → NV12 slots in memory →
//   h264_vaapi (Intel/AMD hardware) or libx264 (CPU) (ffmpeg/).
//
// Both keep a few frame slots: the capture thread fills a free one and publishes it as the
// latest; readers (one encoder per phone, one for the TV) lock the latest while they encode it.
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "video/types.h"

namespace ld::video {

enum class Backend { Nvenc, Vaapi, X264 };

const char* name(Backend b);
// "auto" → nullopt; "nvenc", "vaapi", "x264". Throws on anything else.
std::optional<Backend> parse_backend(const std::string& s);
// The capture path a backend reads from: NVENC from GPU slots, the others from memory.
inline bool on_gpu(Backend b) { return b == Backend::Nvenc; }

// A locked slot: the capture thread won't write into it until this is destroyed.
class Picture {
public:
    virtual ~Picture() = default;
    virtual uint64_t seq() const = 0;  // increases by one per captured frame
    virtual uint32_t width() const = 0;
    virtual uint32_t height() const = 0;
};

// H.264 (High profile, no B-frames) from the pictures of one Store, opened at the first
// picture's size and again if the size changes. IDR on the first frame, on request and every
// idr_interval. One thread at a time.
class Encoder {
public:
    virtual ~Encoder() = default;
    // Pictures must come from the Store the encoder was opened for.
    virtual Packet encode(const Picture& picture, bool force_idr) = 0;
};

// The slots, shared by the capture thread and every reader. Thread-safe.
class Store {
public:
    virtual ~Store() = default;
    // Current slot size: every frame is scaled to it. (0, 0) before the first frame when
    // capturing at the screen's size.
    virtual std::pair<uint32_t, uint32_t> size() const = 0;
    // Locks the newest frame. nullptr until the first frame arrives.
    virtual std::unique_ptr<Picture> lock_latest() const = 0;
    // An encoder for this store's pictures (NVENC for GPU slots, FFmpeg's for memory slots).
    virtual std::unique_ptr<Encoder> open_encoder(EncoderConfig config, std::chrono::nanoseconds idr_interval) const = 0;
};
using Slots = std::shared_ptr<const Store>;

// Whether an encoder works on this PC.
struct Probe {
    Backend backend;
    std::string error;  // empty: it works
};

struct Choice {
    Backend backend;
    std::vector<Probe> probes;  // every encoder, in Backend order
};

// Checks every encoder, each by opening a small encoder with every config, then picks `wanted`,
// or with auto NVENC, else x264. VAAPI only when asked for: it's untested. Throws with the
// reasons if the pick doesn't work. Logs the choice and the encoders that don't work.
Choice choose(std::optional<Backend> wanted, const std::vector<EncoderConfig>& configs);

}  // namespace ld::video
