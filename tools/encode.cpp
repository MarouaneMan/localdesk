// Captures the screen, encodes each frame (NVENC, VAAPI or x264) and writes the H.264 stream to
// a file.
//
//   encode [--seconds 10] [--out screen.h264] [--png small.png] [--size 1920x1080|native]
//          [--bitrate 16000000] [--encoder auto|nvenc|vaapi|x264] [--verbose]
//
// Prints once per second: fps, encode time (avg/max), bytes per frame, bitrate and keyframes.
// Frames are encoded when GNOME sends them (move the mouse). --png saves the scaled frame
// encoded at ~1 s (CPU copy, debug only, nvenc only) and prints its index in the stream, to
// compare colors. At the end: the process's CPU use (capture + conversion + encode).

#include <CLI/CLI.hpp>
#include <algorithm>
#include <fstream>

#include "capture/capture.h"
#include "capture_common.h"
#include "common/log.h"

using namespace ld;

namespace {

struct Window {
    uint32_t frames = 0, keyframes = 0;
    uint64_t bytes = 0;
    size_t max_bytes = 0;
    double enc_sum = 0, enc_max = 0;

    void add(size_t size, bool keyframe, double encode_ms) {
        frames++;
        keyframes += keyframe;
        bytes += size;
        max_bytes = std::max(max_bytes, size);
        enc_sum += encode_ms;
        enc_max = std::max(enc_max, encode_ms);
    }
    void print(const char* label, double secs) const {
        double n = std::max(frames, 1u);
        printf("%s: %5.1f fps | encode %4.2f avg / %5.2f max ms | %6.0f avg / %6zu max B/frame | %6.2f Mbit/s | %u key\n", label,
               frames / secs, enc_sum / n, enc_max, double(bytes) / n, max_bytes, double(bytes) * 8.0 / secs / 1e6, keyframes);
    }
};

double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

}  // namespace

int main(int argc, char** argv) {
    uint64_t seconds = 10;
    std::string out = "screen.h264", png, size = "1920x1080", encoder_name = "auto";
    uint32_t bitrate = 16'000'000;
    bool verbose = false;
    CLI::App app{"Captures the screen, encodes it and writes the H.264 stream to a file"};
    app.add_option("--seconds", seconds)->capture_default_str();
    app.add_option("--out", out)->capture_default_str();
    app.add_option("--png", png, "Save one scaled frame as PNG");
    app.add_option("--size", size, "Output size, or \"native\" for no scaling")->capture_default_str();
    app.add_option("--bitrate", bitrate, "CBR bitrate in bit/s")->capture_default_str();
    app.add_option("--encoder", encoder_name, "auto, nvenc, vaapi or x264")->capture_default_str();
    app.add_flag("--verbose", verbose);
    CLI11_PARSE(app, argc, argv);
    log::init("info");
    tools::on_ctrl_c();
    try {
        auto config = video::EncoderConfig::low_latency(bitrate);
        auto backend = video::choose(video::parse_backend(encoder_name), {config}).backend;
        auto capture = capture::Capture::start({verbose, capture::Size::parse(size), false, backend});
        try {
            auto encoder = capture->slots()->open_encoder(config, std::chrono::seconds(10));
            auto cpu_start = tools::cpu_seconds();
            std::ofstream file(out, std::ios::binary);
            if (!file) fail("create " + out);
            auto start = Clock::now();
            auto deadline = start + std::chrono::seconds(seconds);
            Window total, window;
            auto window_start = Clock::now();
            uint64_t index = 0;
            uint64_t seen = capture->frames()->version();
            while (Clock::now() < deadline) {
                if (tools::interrupted) {
                    printf("ctrl+c\n");
                    break;
                }
                if (!capture->frames()->wait_changed(seen, std::min(deadline, Clock::now() + std::chrono::milliseconds(200)))) {
                    if (capture->frames()->closed()) {
                        printf("capture thread stopped\n");
                        break;
                    }
                    continue;
                }
                auto frame = capture->slots()->lock_latest();
                if (!frame) continue;
                auto packet = encoder->encode(*frame, false);
                if (since(start) >= 1 && !png.empty()) {
                    tools::save_png(*frame, png);
                    printf("png: stream frame #%llu (0-based)\n", (unsigned long long)index);
                    png.clear();
                }
                frame.reset();
                file.write(reinterpret_cast<const char*>(packet.data->data()), std::streamsize(packet.data->size()));
                index++;
                window.add(packet.data->size(), packet.keyframe, packet.encode_ms);
                total.add(packet.data->size(), packet.keyframe, packet.encode_ms);
                if (since(window_start) >= 1) {
                    window.print("1s", since(window_start));
                    window = {};
                    window_start = Clock::now();
                }
            }
            total.print("total", since(start));
            printf("wrote %s (%llu frames), encoder %s\n", out.c_str(), (unsigned long long)index, video::name(backend));
            auto cpu_end = tools::cpu_seconds();
            if (cpu_start && cpu_end) printf("cpu: %.1f%% of one core over %.1f s\n", (*cpu_end - *cpu_start) / since(start) * 100.0, since(start));
        } catch (...) {
            capture->stop();
            throw;
        }
        capture->stop();
        printf("stopped\n");
    } catch (const std::exception& e) {
        fprintf(stderr, "Error: %s\n", e.what());
        return 1;
    }
}
