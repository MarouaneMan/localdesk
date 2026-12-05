#include "ffmpeg/slots.h"

#include <algorithm>
#include <chrono>
#include <thread>
#include <format>

#include "common/log.h"
#include "ffmpeg/encoder.h"
#include "ffmpeg/lib.h"

namespace ld::ff {

MemPicture::~MemPicture() { owner_->unlock(slot_); }

std::shared_ptr<MemSlots> MemSlots::create(video::Backend backend, std::optional<std::pair<uint32_t, uint32_t>> size) {
    const Lib& ff = lib();  // throws if FFmpeg can't be loaded
    auto [w, h] = size.value_or(std::pair<uint32_t, uint32_t>{0, 0});
    std::shared_ptr<MemSlots> s(new MemSlots(backend, w, h));
    s->sws_ = ff.sws_alloc_context();
    s->in_ = ff.av_frame_alloc();
    s->out_ = ff.av_frame_alloc();
    if (!s->sws_ || !s->in_ || !s->out_) fail("out of memory");
    // Bilinear like the GPU path; slice threads, so a 1440p frame converts in a few ms.
    s->sws_->flags = SWS_BILINEAR;
    s->sws_->threads = int(std::clamp(std::thread::hardware_concurrency() / 2, 1u, 8u));
    if (w) {
        std::lock_guard lock(s->mu_);
        s->resize(w, h);
    }
    return s;
}

MemSlots::~MemSlots() {
    if (!sws_ && !in_ && !out_) return;
    const Lib& ff = lib();
    ff.sws_free_context(&sws_);
    ff.av_frame_free(&in_);
    ff.av_frame_free(&out_);
}

void MemSlots::resize(uint32_t w, uint32_t h) {
    for (auto& s : slots_) s.data.assign(size_t(w) * h * 3 / 2, 0);
    w_ = w;
    h_ = h;
    latest_ = -1;
}

std::pair<uint32_t, uint32_t> MemSlots::size() const {
    std::lock_guard lock(mu_);
    return {w_, h_};
}

std::unique_ptr<video::Picture> MemSlots::lock_latest() const {
    std::lock_guard lock(mu_);
    if (latest_ < 0) return nullptr;
    Slot& s = slots_[latest_];
    s.locks++;
    const uint8_t* y = s.data.data();
    return std::make_unique<MemPicture>(shared_from_this(), latest_, seq_, w_, h_, y, y + size_t(w_) * h_);
}

std::unique_ptr<video::Encoder> MemSlots::open_encoder(video::EncoderConfig config, std::chrono::nanoseconds idr_interval) const {
    return std::make_unique<Encoder>(backend_, config, idr_interval);
}

void MemSlots::unlock(int slot) const {
    std::lock_guard lock(mu_);
    if (slots_[slot].locks > 0) slots_[slot].locks--;
}

MemSlots::Written MemSlots::write(const uint8_t* src, uint32_t width, uint32_t height, uint32_t stride, bool alpha) {
    const Lib& ff = lib();
    int slot = -1;
    {
        std::lock_guard lock(mu_);
        // NV12 (4:2:0) needs an even size: an odd screen size is scaled down by a pixel.
        if (native_ && (w_ != (width & ~1u) || h_ != (height & ~1u))) {
            for (auto& s : slots_)
                if (s.locks) return {.busy = true};  // resized while a reader holds a slot
            resize(width & ~1u, height & ~1u);
        }
        for (int i = 0; i < SLOTS && slot < 0; i++)
            if (i != latest_ && slots_[i].locks == 0) slot = i;
    }
    if (slot < 0) return {.busy = true};
    // Readers only lock the latest slot, so this one stays ours until it's published, and its
    // size only changes on this thread.
    auto t0 = std::chrono::steady_clock::now();
    uint32_t w = w_, h = h_;
    // Full-range RGB in, BT.709 limited-range NV12 out: what NVENC produces and the stream's VUI
    // says. swscale sets itself up again when any of this changes (size, BGRx/BGRA).
    in_->format = alpha ? AV_PIX_FMT_BGRA : AV_PIX_FMT_BGR0;
    in_->width = int(width);
    in_->height = int(height);
    in_->data[0] = const_cast<uint8_t*>(src);
    in_->linesize[0] = int(stride);
    in_->color_range = AVCOL_RANGE_JPEG;
    in_->colorspace = AVCOL_SPC_RGB;
    in_->color_primaries = AVCOL_PRI_BT709;
    in_->color_trc = AVCOL_TRC_BT709;
    uint8_t* y = slots_[slot].data.data();
    out_->format = AV_PIX_FMT_NV12;
    out_->width = int(w);
    out_->height = int(h);
    out_->data[0] = y;
    out_->data[1] = y + size_t(w) * h;
    out_->linesize[0] = out_->linesize[1] = int(w);
    out_->color_range = AVCOL_RANGE_MPEG;
    out_->colorspace = AVCOL_SPC_BT709;
    out_->color_primaries = AVCOL_PRI_BT709;
    out_->color_trc = AVCOL_TRC_BT709;
    int r = ff.sws_scale_frame(sws_, out_, in_);
    // Not refcounted: unref only resets the fields, the memory stays ours and PipeWire's.
    ff.av_frame_unref(in_);
    ff.av_frame_unref(out_);
    if (r < 0) fail(std::format("swscale {}x{} -> NV12 {}x{}: {}", width, height, w, h, error(r)));
    double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();

    std::lock_guard lock(mu_);
    latest_ = slot;
    seq_++;
    return {false, slot, seq_, w, h, ms};
}

}  // namespace ld::ff
