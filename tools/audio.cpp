// Captures what the PC plays (the default output's monitor) and prints, per second, the samples
// received, chunk count and peak level.
//
//   audio [--seconds 5]

#include <CLI/CLI.hpp>
#include <cstdlib>

#include "capture/audio.h"
#include "common/log.h"

using namespace ld;

int main(int argc, char** argv) {
    uint64_t seconds = 5;
    CLI::App app{"Captures what the PC plays and prints samples/s and peak level"};
    app.add_option("--seconds", seconds)->capture_default_str();
    CLI11_PARSE(app, argc, argv);
    log::init("info");
    try {
        auto chunks = std::make_shared<Channel<capture::AudioChunk>>();
        auto capture = capture::AudioCapture::start(chunks);
        auto end = Clock::now() + std::chrono::seconds(seconds);
        auto window = Clock::now();
        size_t frames = 0, count = 0;
        int peak = 0;
        while (Clock::now() < end) {
            if (auto chunk = chunks->pop_until(Clock::now() + std::chrono::milliseconds(100))) {
                frames += chunk->samples.size() / capture::CHANNELS;
                count++;
                for (int16_t s : chunk->samples) peak = std::max(peak, std::abs(int(s)));
            }
            if (Clock::now() - window >= std::chrono::seconds(1)) {
                printf("%zu frames (%.3f s of %u Hz) in %zu chunks, peak %d\n", frames, double(frames) / capture::SAMPLE_RATE,
                       capture::SAMPLE_RATE, count, peak);
                frames = count = 0;
                peak = 0;
                window = Clock::now();
            }
        }
        capture->stop();
    } catch (const std::exception& e) {
        fprintf(stderr, "Error: %s\n", e.what());
        return 1;
    }
}
