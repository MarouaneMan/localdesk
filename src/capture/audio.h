// What the PC plays: a PipeWire capture stream on the monitor of the default output (sink), as
// 48 kHz stereo S16, on its own thread. PipeWire resamples and follows the default output when
// it changes. This uses the user's PipeWire session directly, no portal.
#pragma once

#include <memory>
#include <thread>
#include <vector>

#include "common/sync.h"

namespace ld::capture {

inline constexpr uint32_t SAMPLE_RATE = 48'000;
inline constexpr size_t CHANNELS = 2;

// Samples as PipeWire delivered them.
struct AudioChunk {
    std::vector<int16_t> samples;  // interleaved L, R
    // When the process callback got them (the end of the chunk, give or take PipeWire's quantum).
    Clock::time_point received;
};

using AudioChunks = std::shared_ptr<Channel<AudioChunk>>;

struct QuitSignal;

class AudioCapture {
public:
    // Starts capturing; chunks go to `out` until stop() or destruction. Throws if the stream
    // can't be set up.
    static std::unique_ptr<AudioCapture> start(AudioChunks out);
    ~AudioCapture();
    void stop();

private:
    AudioCapture() = default;
    std::shared_ptr<QuitSignal> quit_;
    std::thread thread_;
};

}  // namespace ld::capture
