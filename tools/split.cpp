// Prints the frames and keyframes found in an Annex B H.264 file.
// Usage: h264-split [path]   (default: test-data/test.h264)

#include <cstdio>
#include <exception>

#include "common/util.h"
#include "h264/h264.h"

int main(int argc, char** argv) {
    try {
        std::string path = argc > 1 ? argv[1] : "test-data/test.h264";
        std::string bytes = ld::read_file(path);
        auto frames = ld::h264::split_frames({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()});
        size_t total = 0;
        for (auto& f : frames) total += f.data.size();
        printf("%zu frames, %zu bytes (file %zu)\n", frames.size(), total, bytes.size());
        for (size_t i = 0; i < frames.size(); i++) {
            if (frames[i].key) printf("keyframe at %zu: %zu bytes\n", i, frames[i].data.size());
        }
    } catch (const std::exception& e) {
        fprintf(stderr, "Error: %s\n", e.what());
        return 1;
    }
}
