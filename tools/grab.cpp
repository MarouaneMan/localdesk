// Captures the screen into CUDA and prints what arrives.
//
//   grab [--seconds 5] [--png shot.png] [--size 1920x1080|native] [--verbose]
//
// Prints the negotiated format and modifier, then once per second: fps and average/max frame
// interval. --png copies one frame back to the CPU (debug only) after the first second. GNOME
// sends frames only when the screen changes, so move the mouse.

#include <CLI/CLI.hpp>
#include <algorithm>

#include "capture/capture.h"
#include "capture_common.h"
#include "common/log.h"

using namespace ld;

namespace {

struct Window {
    uint32_t frames = 0;
    double interval_sum = 0, interval_max = 0;

    void add(std::optional<double> interval_ms) {
        frames++;
        if (interval_ms) {
            interval_sum += *interval_ms;
            interval_max = std::max(interval_max, *interval_ms);
        }
    }
    void print(const char* label, double secs) const {
        printf("%s: %5.1f fps | interval %5.1f avg / %5.1f max ms\n", label, frames / secs, interval_sum / std::max(frames, 1u),
               interval_max);
    }
};

double since(Clock::time_point t) { return std::chrono::duration<double>(Clock::now() - t).count(); }

}  // namespace

int main(int argc, char** argv) {
    uint64_t seconds = 5;
    std::string png, size = "1920x1080";
    bool verbose = false;
    CLI::App app{"Captures the screen into CUDA and prints what arrives"};
    app.add_option("--seconds", seconds)->capture_default_str();
    app.add_option("--png", png, "Save one frame as PNG");
    app.add_flag("--verbose", verbose, "EGL/CUDA details and negotiation steps");
    app.add_option("--size", size, "Output size, or \"native\" for no scaling")->capture_default_str();
    CLI11_PARSE(app, argc, argv);
    log::init("info");
    tools::on_ctrl_c();
    try {
        auto capture = capture::Capture::start({verbose, capture::Size::parse(size), false, video::Backend::Nvenc});
        auto cpu_start = tools::cpu_seconds();
        auto start = Clock::now();
        auto deadline = start + std::chrono::seconds(seconds);
        Window total, window;
        auto window_start = Clock::now();
        std::optional<Clock::time_point> last;
        bool printed_format = false;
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
            if (!printed_format) {
                if (auto f = capture->format()->get()) {
                    printf("format: %s %ux%u, DMA-BUF modifier %#018llx, GNOME max %.2f fps\n", f->format.c_str(), f->width,
                           f->height, (unsigned long long)f->modifier, f->max_fps);
                    printed_format = true;
                }
            }
            auto info = capture->frames()->get();
            if (!info) continue;
            std::optional<double> interval;
            if (last) interval = std::chrono::duration<double, std::milli>(info->captured_at - *last).count();
            last = info->captured_at;
            window.add(interval);
            total.add(interval);
            if (since(window_start) >= 1) {
                window.print("1s", since(window_start));
                window = {};
                window_start = Clock::now();
            }
            if (since(start) >= 1 && !png.empty()) {
                auto frame = capture->slots()->lock_latest();
                if (!frame) fail("no frame to save");
                tools::save_png(*frame, png);
                png.clear();
            }
        }
        total.print("total", since(start));
        if (!png.empty()) printf("no PNG: no frame after the first second (%s not written)\n", png.c_str());
        auto cpu_end = tools::cpu_seconds();
        if (cpu_start && cpu_end) printf("cpu: %.1f%% of one core over %.1f s\n", (*cpu_end - *cpu_start) / since(start) * 100.0, since(start));
        capture->stop();
        printf("stopped\n");
    } catch (const std::exception& e) {
        fprintf(stderr, "Error: %s\n", e.what());
        return 1;
    }
}
