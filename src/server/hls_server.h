// The TV stream: HLS (MPEG-TS segments + a live playlist) over plain HTTP, with the PC's audio.
// Everything lives in memory.
//
// - GET /stream.m3u8: the live playlist (the last 3 segments of 2 s).
// - GET /seg<N>.ts: one segment.
// - GET /tv.m3u: an IPTV channel list with one entry pointing at the playlist, for TV apps.
//
// On demand: the first playlist or segment request starts the pipeline (its own encoder on the
// shared capture, at a steady frame rate, plus audio capture), and it stops after IDLE_STOP
// without such requests. The first playlist request waits until START_SEGMENTS segments exist
// (~4 s).
//
// The video encoder runs in quality mode (VBR at a constant-quality target, capped), with an IDR
// every segment. Frames are encoded on a fixed clock (--hls-fps), repeating the last captured
// frame when GNOME sends nothing, so segments keep coming on an idle screen.
#pragma once

#include <atomic>
#include <condition_variable>
#include <memory>
#include <mutex>
#include <optional>
#include <thread>

#include "common/fd.h"
#include "capture/capture.h"
#include "video/video.h"
#include "hls/hls.h"
#include "server/status.h"

namespace ld::server {

struct HlsConfig {
    uint16_t port;
    uint32_t fps;
    uint32_t cq;  // NVENC constant-quality target (lower is better)
    uint32_t max_bitrate;
    uint32_t audio_bitrate;
};

class Hls : public std::enable_shared_from_this<Hls> {
public:
    // `frames` says when each captured frame arrived, for the video timestamps.
    Hls(video::Slots slots, capture::Frames frames, std::shared_ptr<Status> status, HlsConfig cfg);
    ~Hls();

    // Binds the HTTP port and serves (and stops idle pipelines) until shutdown().
    void bind();
    // The URL for TV apps.
    std::string url() const;
    // Stops the pipeline and the server.
    void shutdown();

    struct Pipeline {
        std::atomic<bool> stop{false};
        std::atomic<bool> finished{false};
        std::thread thread;
    };

private:
    void idle_loop();
    void connection(Fd fd, SockAddr addr);
    std::optional<std::string> playlist();
    Bytes segment(uint64_t seq);
    void watching();
    void run_pipeline(const std::atomic<bool>& stop);
    static void stop_pipeline(std::unique_ptr<Pipeline> p);

    video::Slots slots_;
    capture::Frames frames_;
    std::shared_ptr<Status> status_;
    HlsConfig cfg_;

    std::mutex m_;
    std::condition_variable segments_cv_;  // a new segment (with m_)
    hls::Playlist playlist_;
    Clock::time_point last_request_;
    std::unique_ptr<Pipeline> pipeline_;
    std::optional<Clock::time_point> last_start_;

    std::atomic<bool> quitting_{false};
    std::unique_ptr<Acceptor> acceptor_;
    std::thread idler_;
    std::mutex idle_m_;
    std::condition_variable idle_cv_;
};

}  // namespace ld::server
