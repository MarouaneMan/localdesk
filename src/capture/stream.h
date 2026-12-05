#pragma once

#include <functional>

#include "capture/capture.h"

namespace ld::capture {

struct StreamSetup {
    int fd;
    uint32_t node_id;
    bool verbose;
    Size size;
    video::Backend backend;
    Frames frames;
    Formats format;
    std::shared_ptr<QuitSignal> quit;
    std::function<void(video::Slots)> ready;
};

// The capture thread's body: calls `ready` once the stream is connected, then runs until quit.
// Throws on failure.
void run_stream(const StreamSetup& setup);

}  // namespace ld::capture
