// Screen frames on the GPU: DMA-BUF → EGLImage → GL texture → one GL blit (bilinear scale)
// into a slot texture that CUDA reads as a CUarray → NVENC H.264. The C side is gpu.c and
// enc.c.
//
// - Importer lives on the capture thread (it holds the GL context) and scales each DMA-BUF
//   into a free slot.
// - Gpu is a shareable handle for readers: lock_latest() holds the newest frame's slot until
//   the returned Frame is destroyed.
// - Encoder encodes locked frames to H.264 (Annex B), from any thread.
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <vector>

#include "common/util.h"
#include "gpu/gpu.h"

namespace ld::gpu {

inline constexpr int MAX_PLANES = GPU_MAX_PLANES;
inline constexpr uint64_t DRM_FORMAT_MOD_INVALID = 0x00ffffffffffffffULL;

constexpr uint32_t fourcc(char a, char b, char c, char d) {
    return uint32_t(uint8_t(a)) | uint32_t(uint8_t(b)) << 8 | uint32_t(uint8_t(c)) << 16 | uint32_t(uint8_t(d)) << 24;
}
// PipeWire BGRx = DRM XRGB8888.
inline constexpr uint32_t DRM_FORMAT_XRGB8888 = fourcc('X', 'R', '2', '4');
// PipeWire BGRA = DRM ARGB8888.
inline constexpr uint32_t DRM_FORMAT_ARGB8888 = fourcc('A', 'R', '2', '4');

using Dmabuf = gpu_dmabuf;

// Owns the context; shared by the Importer, Gpu handles and Frames, closed with the last.
struct Inner {
    explicit Inner(gpu_ctx* c) : ctx(c) {}
    ~Inner() { gpu_close(ctx); }
    Inner(const Inner&) = delete;
    Inner& operator=(const Inner&) = delete;
    gpu_ctx* ctx;
};

class Gpu;

// A locked slot. The capture thread won't write into it until this is destroyed, so any CUDA
// work reading cuda_array() must finish before then.
class Frame {
public:
    Frame(std::shared_ptr<Inner> inner, gpu_frame raw) : inner_(std::move(inner)), raw_(raw) {}
    ~Frame() { gpu_unlock(inner_->ctx, raw_.slot); }
    Frame(const Frame&) = delete;
    Frame& operator=(const Frame&) = delete;

    int slot() const { return raw_.slot; }
    uint64_t seq() const { return raw_.seq; }
    uint32_t width() const { return raw_.width; }
    uint32_t height() const { return raw_.height; }
    // The slot as a CUarray (RGBA8 texels: R, G, B, x bytes).
    void* cuda_array() const { return raw_.array; }
    // Debug only: the frame in host memory, R, G, B, x bytes per pixel, tightly packed.
    std::vector<uint8_t> download() const;

private:
    friend class Encoder;
    std::shared_ptr<Inner> inner_;
    gpu_frame raw_;
};

// Reader handle, cheap to copy and usable from any thread.
class Gpu {
public:
    Gpu() = default;
    explicit Gpu(std::shared_ptr<Inner> inner) : inner_(std::move(inner)) {}
    // Current slot size: every frame is scaled to it. (0, 0) before the first frame when opened
    // without scaling.
    std::pair<uint32_t, uint32_t> size() const;
    // Locks the newest frame. nullptr until the first frame arrives.
    std::unique_ptr<Frame> lock_latest() const;
    bool valid() const { return bool(inner_); }

private:
    friend class Encoder;
    std::shared_ptr<Inner> inner_;
};

// Capture-thread side: the GL context is current on the thread that opened it.
class Importer {
public:
    // Opens the EGL device display, GL context and CUDA context on the calling thread. Every
    // frame is scaled to `size`; nullopt keeps the screen's size (no scaling).
    Importer(bool verbose, std::optional<std::pair<uint32_t, uint32_t>> size);
    ~Importer();
    Importer(const Importer&) = delete;
    Importer& operator=(const Importer&) = delete;

    Gpu gpu() const { return Gpu(inner_); }
    // DRM modifiers EGL can import for `fourcc` as a 2D texture.
    std::vector<uint64_t> modifiers(uint32_t fourcc) const;

    struct Imported {
        bool busy = false;  // every slot was held by a reader; the frame was dropped
        int slot = -1;
        uint64_t seq = 0;
        uint32_t width = 0, height = 0;
    };
    // Scales the DMA-BUF into a free slot. When this returns, the DMA-BUF is no longer read.
    Imported import(const Dmabuf& buf);
    // Forgets the cached import of a DMA-BUF fd that PipeWire is removing.
    void forget(int fd);

private:
    std::shared_ptr<Inner> inner_;
};

// One encoded frame.
struct Packet {
    Bytes data;  // Annex B access unit (AUD first; SPS/PPS before the IDR of a keyframe)
    bool keyframe = false;
    double encode_ms = 0;  // map + encode + bitstream read
};

// How an Encoder spends bits.
struct EncoderConfig {
    // Interactive streaming: P4 + ultra-low-latency tuning, CBR at `bitrate` bit/s with a
    // one-frame VBV at a nominal 60 fps.
    static EncoderConfig low_latency(uint32_t bitrate) { return {bitrate, 0, 0, 60}; }
    // Watching (HLS): P5 + high-quality tuning, VBR aiming at constant quality `cq` (1 to 51,
    // lower is better), never above max_bitrate bit/s, rate control planned for `fps`.
    static EncoderConfig quality(uint32_t cq, uint32_t max_bitrate, uint32_t fps) { return {0, max_bitrate, cq, fps}; }

    uint32_t bitrate, max_bitrate, cq, fps;
};

// H.264 encoder (NVENC) for the frames of a Gpu: High profile, no B-frames, IDR on request and
// every idr_interval; rate control from EncoderConfig. Opened on the first frame, at its size,
// and opened again if the frame size changes. Use it from one thread at a time.
class Encoder {
public:
    Encoder(const Gpu& gpu, EncoderConfig config, std::chrono::nanoseconds idr_interval);
    ~Encoder();
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;

    // Opens and closes a small NVENC session with these settings (catches a missing driver or
    // library early).
    static void check(const Gpu& gpu, EncoderConfig config);
    // Encodes a locked frame. The first frame, force_idr and the IDR interval give an IDR.
    Packet encode(const Frame& frame, bool force_idr);
    // Times a slot's CUarray changed handle and was registered with NVENC again.
    uint64_t reregistrations() const;

private:
    void reopen(uint32_t w, uint32_t h);
    void close();

    Gpu gpu_;
    gpu_enc* enc_ = nullptr;
    uint32_t w_ = 0, h_ = 0;
    EncoderConfig config_;
    std::chrono::nanoseconds idr_interval_;
    std::optional<std::chrono::steady_clock::time_point> last_idr_;
    uint64_t reregistrations_ = 0;
};

}  // namespace ld::gpu
