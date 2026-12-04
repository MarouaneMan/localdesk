// Frame sources and the per-client send loop that drives them.
//
// One thread per session runs stream_session: it waits on a Wakeup that the control channel
// and the source poke, so a click is handled right away even when no frame is coming (an idle
// screen sends none).
#pragma once

#include <atomic>
#include <memory>
#include <optional>

#include "capture/capture.h"
#include "common/sync.h"
#include "common/util.h"
#include "h264/h264.h"
#include "transport/transport.h"

namespace ld::server {

struct Frame {
    bool keyframe;
    Bytes payload;
};

// Produces encoded frames. The source sets the pace: poll() returns the next frame once it's
// ready (a fixed rate for the file and fake sources, the screen's rate for the screen), and
// nullopt before that.
class Source {
public:
    virtual ~Source() = default;
    // Pokes `w` when a frame may be ready (sources driven by something else than time).
    virtual void attach(const std::shared_ptr<Wakeup>& w) = 0;
    // The next frame, if ready. Throws to end the session.
    virtual std::optional<Frame> poll() = 0;
    // When poll() should be tried again at the latest (max: only on a wakeup).
    virtual Clock::time_point deadline() const = 0;
    // Make the next frame a keyframe (the client lost its reference frames).
    virtual void request_keyframe() = 0;
};

// Fixed frame rate for sources that have no clock of their own. Missed ticks are skipped, so a
// slow session doesn't get a burst to catch up.
class Pacer {
public:
    explicit Pacer(uint32_t fps) : period_(std::chrono::nanoseconds(1'000'000'000 / fps)), next_(Clock::now()) {}
    // True (and the next tick scheduled) if a tick is due.
    bool due();
    Clock::time_point next() const { return next_; }

private:
    Clock::duration period_;
    Clock::time_point next_;
};

struct Options {
    // Where clicks from the client go (--source screen without --view-only).
    std::optional<capture::Input> input;
    // Every chaos_every'th frame is written chaos_delay late (0 = off).
    uint32_t chaos_every = 0;
    Clock::duration chaos_delay{};
};

// Microseconds since the server started, on a monotonic clock.
uint64_t now_us();

// Sends frames from `source` to `session` as the source produces them, until the connection
// fails, the source fails or `stop` is set, and forces a keyframe when the client asks for one.
// Throws on failure.
void stream_session(transport::Session& session, Source& source, const Options& opts, const std::atomic<bool>& stop,
                    const std::shared_ptr<Wakeup>& wake);

// ---- sources ----

// Fake video frames, not decodable; useful to test the transport alone.
std::unique_ptr<Source> fake_source(uint32_t fps);

// The file's frames, loaded once and shared by all sessions.
struct Clip {
    std::vector<std::pair<bool, Bytes>> frames;
    static std::shared_ptr<const Clip> load(const std::filesystem::path& path);
};
// Plays an Annex B H.264 file in a loop, standing in for the encoder.
std::unique_ptr<Source> file_source(std::shared_ptr<const Clip> clip, uint32_t fps);

// The live screen: one NVENC encoder per session, a frame whenever GNOME delivers one.
std::unique_ptr<Source> screen_source(gpu::Gpu gpu, capture::Frames frames, uint32_t bitrate);

}  // namespace ld::server
