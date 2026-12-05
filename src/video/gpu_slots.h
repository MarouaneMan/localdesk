// The GPU slots (gpu::Gpu) seen as a video::Store, for the NVENC path.
#pragma once

#include "gpu/gpu.hpp"
#include "video/video.h"

namespace ld::video {

class GpuPicture final : public Picture {
public:
    explicit GpuPicture(std::unique_ptr<gpu::Frame> f) : f_(std::move(f)) {}
    uint64_t seq() const override { return f_->seq(); }
    uint32_t width() const override { return f_->width(); }
    uint32_t height() const override { return f_->height(); }
    const gpu::Frame& frame() const { return *f_; }

private:
    std::unique_ptr<gpu::Frame> f_;
};

class GpuSlots final : public Store {
public:
    explicit GpuSlots(gpu::Gpu gpu) : gpu_(std::move(gpu)) {}
    std::pair<uint32_t, uint32_t> size() const override { return gpu_.size(); }
    std::unique_ptr<Picture> lock_latest() const override {
        auto f = gpu_.lock_latest();
        if (!f) return nullptr;
        return std::make_unique<GpuPicture>(std::move(f));
    }
    std::unique_ptr<Encoder> open_encoder(EncoderConfig config, std::chrono::nanoseconds idr_interval) const override;
    const gpu::Gpu& gpu() const { return gpu_; }

private:
    gpu::Gpu gpu_;
};

}  // namespace ld::video
