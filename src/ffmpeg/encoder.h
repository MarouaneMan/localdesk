// H.264 through FFmpeg, from MemSlots pictures: h264_vaapi (frames uploaded to a VAAPI surface)
// or libx264 (on the CPU). Synchronous like NVENC: one frame in, its packet out.
#pragma once

#include <chrono>
#include <optional>

#include "ffmpeg/slots.h"

struct AVCodecContext;
struct AVBufferRef;
struct AVFrame;
struct AVPacket;

namespace ld::ff {

class Encoder final : public video::Encoder {
public:
    // `backend` is Vaapi or X264. Nothing is opened until the first frame.
    Encoder(video::Backend backend, video::EncoderConfig config, std::chrono::nanoseconds idr_interval);
    ~Encoder() override;
    Encoder(const Encoder&) = delete;
    Encoder& operator=(const Encoder&) = delete;

    // Opens and closes a small encoder with these settings: throws if this PC can't do it.
    static void check(video::Backend backend, video::EncoderConfig config);

    video::Packet encode(const video::Picture& picture, bool force_idr) override;

private:
    void open(uint32_t w, uint32_t h);
    void close();

    video::Backend backend_;
    video::EncoderConfig config_;
    std::chrono::nanoseconds idr_interval_;
    std::optional<std::chrono::steady_clock::time_point> last_idr_;
    uint32_t w_ = 0, h_ = 0;
    int64_t pts_ = 0;
    AVCodecContext* ctx_ = nullptr;
    AVBufferRef* device_ = nullptr;  // VAAPI
    AVBufferRef* frames_ = nullptr;  // VAAPI surface pool
    AVFrame* sw_ = nullptr;          // the slot, described for FFmpeg (no copy)
    AVFrame* hw_ = nullptr;          // VAAPI surface
    AVPacket* pkt_ = nullptr;
};

}  // namespace ld::ff
