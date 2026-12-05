// Frame slots in memory for the FFmpeg encoders: the capture thread converts each BGRx/BGRA
// screen buffer with swscale (bilinear scale + BT.709 limited-range NV12, like NVENC's own
// conversion) into a free slot; encoders lock the latest.
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <vector>

#include "video/video.h"

struct SwsContext;
struct AVFrame;

namespace ld::ff {

inline constexpr int SLOTS = 3;

class MemSlots;

// A locked NV12 slot.
class MemPicture final : public video::Picture {
public:
    MemPicture(std::shared_ptr<const MemSlots> owner, int slot, uint64_t seq, uint32_t w, uint32_t h, const uint8_t* y,
               const uint8_t* uv)
        : owner_(std::move(owner)), slot_(slot), seq_(seq), w_(w), h_(h), y_(y), uv_(uv) {}
    ~MemPicture() override;

    uint64_t seq() const override { return seq_; }
    uint32_t width() const override { return w_; }
    uint32_t height() const override { return h_; }
    // NV12: a full-size Y plane, then half-size interleaved U/V; both `width` bytes per row.
    const uint8_t* y() const { return y_; }
    const uint8_t* uv() const { return uv_; }
    int stride() const { return int(w_); }
    const MemSlots* owner() const { return owner_.get(); }

private:
    std::shared_ptr<const MemSlots> owner_;
    int slot_;
    uint64_t seq_;
    uint32_t w_, h_;
    const uint8_t *y_, *uv_;
};

class MemSlots final : public video::Store, public std::enable_shared_from_this<MemSlots> {
public:
    // Every frame is scaled to `size`; nullopt keeps the screen's size. Needs FFmpeg (throws).
    static std::shared_ptr<MemSlots> create(video::Backend backend, std::optional<std::pair<uint32_t, uint32_t>> size);
    ~MemSlots() override;

    std::pair<uint32_t, uint32_t> size() const override;
    std::unique_ptr<video::Picture> lock_latest() const override;
    // h264_vaapi or libx264, as given to create().
    std::unique_ptr<video::Encoder> open_encoder(video::EncoderConfig config, std::chrono::nanoseconds idr_interval) const override;

    // Capture thread only.
    struct Written {
        bool busy = false;  // every free slot was held by a reader; the frame was dropped
        int slot = -1;
        uint64_t seq = 0;
        uint32_t width = 0, height = 0;
        double convert_ms = 0;
    };
    // Converts one screen buffer (4 bytes per pixel, `stride` bytes per row) into a free slot
    // and publishes it. `alpha`: BGRA rather than BGRx (the alpha is ignored either way).
    Written write(const uint8_t* src, uint32_t width, uint32_t height, uint32_t stride, bool alpha);

private:
    friend class MemPicture;
    MemSlots(video::Backend backend, uint32_t w, uint32_t h) : backend_(backend), native_(w == 0), w_(w), h_(h) {}
    void unlock(int slot) const;
    void resize(uint32_t w, uint32_t h);  // mu_ held, no locks

    struct Slot {
        std::vector<uint8_t> data;  // Y then UV
        int locks = 0;
    };

    video::Backend backend_;
    bool native_;
    // Capture thread only.
    SwsContext* sws_ = nullptr;
    AVFrame* in_ = nullptr;   // the screen buffer, described for swscale
    AVFrame* out_ = nullptr;  // the slot being written

    mutable std::mutex mu_;
    mutable Slot slots_[SLOTS];
    uint32_t w_, h_;
    int latest_ = -1;
    uint64_t seq_ = 0;
};

}  // namespace ld::ff
