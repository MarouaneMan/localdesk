// Screen capture: GNOME ScreenCast portal → PipeWire → frame slots. For NVENC, DMA-BUFs scaled
// into GPU slots (gpu/); for the FFmpeg encoders, buffers in memory converted into NV12 slots
// in memory (ffmpeg/slots.h).
//
// Capture::start asks the portal for the monitor (a dialog the first time, then a saved restore
// token), runs the PipeWire stream on its own thread and publishes the newest frame on a Watch.
// A slow consumer just skips frames. GNOME sends frames only when the screen changes (cursor
// motion counts), so an idle screen gives ~0 fps.
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "capture/portal.h"
#include "common/sync.h"
#include "video/video.h"

struct spa_source;
struct pw_loop;

namespace ld::capture {

// The newest captured frame (already scaled to the slot size). Lock its slot with
// Store::lock_latest; a newer frame may already have replaced it by then, which is fine.
struct FrameInfo {
    int slot = -1;
    uint64_t seq = 0;
    uint32_t width = 0, height = 0;
    Clock::time_point captured_at{};  // when the frame was in its slot
};

// What PipeWire negotiated.
struct StreamFormat {
    std::string format;
    uint32_t width = 0, height = 0;
    uint64_t modifier = 0;  // DMA-BUF only
    double max_fps = 0;  // GNOME's maximum frame rate
};

// Size of the frames in the slots: the screen's (native) or scaled (bilinear).
struct Size {
    bool native = false;
    uint32_t width = 1920, height = 1080;

    // "1920x1080" or "native". Throws on anything else.
    static Size parse(const std::string& s);
    std::string to_string() const;
};

struct Options {
    bool verbose = false;  // print EGL/CUDA details and the negotiation steps
    Size size;
    bool input = false;  // also ask GNOME for pointer control (RemoteDesktop portal)
    // Who reads the frames: NVENC gets GPU slots, the others slots in memory.
    video::Backend backend = video::Backend::Nvenc;
};

using Frames = std::shared_ptr<Watch<std::optional<FrameInfo>>>;
using Formats = std::shared_ptr<Watch<std::optional<StreamFormat>>>;

class Capture {
public:
    static std::unique_ptr<Capture> start(const Options& opts);
    ~Capture();

    // Pointer input into the captured monitor, if Options::input was set.
    std::optional<Input> input() const { return portal_->input(); }
    // The frame slots.
    const video::Slots& slots() const { return slots_; }
    // The newest frame; closed once the capture thread has stopped.
    const Frames& frames() const { return frames_; }
    const Formats& format() const { return format_; }
    // Stops the stream, waits for the thread and closes the portal session. Throws the capture
    // thread's error, if it failed.
    void stop();

private:
    Capture() = default;
    void join();

    video::Slots slots_;
    Frames frames_;
    Formats format_;
    std::unique_ptr<Portal> portal_;
    std::thread thread_;
    std::shared_ptr<struct QuitSignal> quit_;
    std::exception_ptr error_;
    bool stopped_ = false;
};

// Asks a PipeWire loop running on another thread to quit (thread-safe).
struct QuitSignal {
    std::mutex m;
    pw_loop* loop = nullptr;
    spa_source* source = nullptr;
    bool requested = false;
    void request();
};

}  // namespace ld::capture
