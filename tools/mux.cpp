// Offline check of the HLS path without the screen: muxes an Annex B H.264 file (AUD per frame)
// and a generated 440 Hz tone through AudioTrack → Segmenter → Playlist, the same calls the
// server makes, as if they arrived in real time, and writes the playlist and segments to a
// directory.
//
//   hls-mux test-data/test.h264 /tmp/out [fps] [seconds]
//   ffprobe /tmp/out/stream.m3u8

#include <cmath>
#include <cstdio>
#include <filesystem>
#include <format>
#include <numbers>

#include "common/util.h"
#include "h264/h264.h"
#include "hls/hls.h"

using namespace ld;

int main(int argc, char** argv) {
    try {
        std::string input = argc > 1 ? argv[1] : "test-data/test.h264";
        std::filesystem::path out = argc > 2 ? argv[2] : "/tmp/hls-out";
        uint64_t fps = argc > 3 ? std::stoull(argv[3]) : 60;
        uint64_t seconds = argc > 4 ? std::stoull(argv[4]) : 20;
        std::filesystem::create_directories(out);

        std::string bytes = read_file(input);
        auto frames = h264::split_frames({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
        if (frames.empty()) fail("no frames (needs AUDs)");
        constexpr uint64_t rate = 48'000;
        hls::AudioTrack track(uint32_t(rate), 160'000);
        hls::Segmenter seg(2 * hls::CLOCK);
        hls::Playlist list(1000, 2);  // list everything, for checking
        uint64_t audio_sent = 0;      // samples per channel
        double phase = 0;
        for (uint64_t idx = 0; idx < fps * seconds; idx++) {
            uint64_t now_ns = idx * 1'000'000'000 / fps;
            // Audio chunks that "arrived" by now, 1024 samples each.
            while ((audio_sent + 1024) * 1'000'000'000 / rate <= now_ns) {
                std::vector<int16_t> chunk;
                chunk.reserve(2048);
                for (int i = 0; i < 1024; i++) {
                    auto v = int16_t(std::sin(phase) * 8000.0);
                    phase += 2.0 * std::numbers::pi * 440.0 / double(rate);
                    chunk.push_back(v);
                    chunk.push_back(v);
                }
                audio_sent += 1024;
                auto received = hls::Micros(audio_sent * 1'000'000 / rate);
                for (auto& [pts, f] : track.push(chunk, received)) seg.audio(pts, f);
            }
            auto& f = frames[idx % frames.size()];
            if (auto done = seg.video(int64_t(idx * uint64_t(hls::CLOCK) / fps), f.key, f.data)) {
                uint64_t seq = list.push(std::move(*done));
                auto data = list.get(seq);
                write_file(out / std::format("seg{}.ts", seq), std::string(data->begin(), data->end()));
            }
        }
        write_file(out / "stream.m3u8", list.render() + "#EXT-X-ENDLIST\n");
        printf("%zu segments in %s\n", list.size(), out.c_str());
    } catch (const std::exception& e) {
        fprintf(stderr, "Error: %s\n", e.what());
        return 1;
    }
}
