#include "video/video.h"

#include <format>

#include "common/log.h"
#include "ffmpeg/encoder.h"
#include "video/gpu_slots.h"

namespace ld::video {
namespace {

constexpr const char* TARGET = "localdesk";

class NvencEncoder final : public Encoder {
public:
    NvencEncoder(const gpu::Gpu& gpu, EncoderConfig config, std::chrono::nanoseconds idr_interval)
        : enc_(gpu, config, idr_interval) {}
    Packet encode(const Picture& picture, bool force_idr) override {
        auto* p = dynamic_cast<const GpuPicture*>(&picture);
        if (!p) fail("NVENC got a picture that isn't on the GPU");
        return enc_.encode(p->frame(), force_idr);
    }

private:
    gpu::Encoder enc_;
};

void check(Backend b, const std::vector<EncoderConfig>& configs) {
    if (b == Backend::Nvenc) {
        // The whole GPU path: EGL device display on CUDA device 0, then NVENC sessions. The
        // capture thread opens its own later; this one closes with the scope.
        gpu::Importer importer(false, std::nullopt);
        for (const auto& c : configs) gpu::Encoder::check(importer.gpu(), c);
    } else {
        for (const auto& c : configs) ff::Encoder::check(b, c);
    }
}

}  // namespace

const char* name(Backend b) {
    switch (b) {
        case Backend::Nvenc: return "nvenc";
        case Backend::Vaapi: return "vaapi";
        case Backend::X264: return "x264";
    }
    return "?";
}

std::optional<Backend> parse_backend(const std::string& s) {
    if (s == "auto") return std::nullopt;
    for (Backend b : {Backend::Nvenc, Backend::Vaapi, Backend::X264})
        if (s == name(b)) return b;
    fail("encoder must be auto, nvenc, vaapi or x264: " + s);
}

std::unique_ptr<Encoder> GpuSlots::open_encoder(EncoderConfig config, std::chrono::nanoseconds idr_interval) const {
    return std::make_unique<NvencEncoder>(gpu_, config, idr_interval);
}

Choice choose(std::optional<Backend> wanted, const std::vector<EncoderConfig>& configs) {
    Choice out{};
    for (Backend b : {Backend::Nvenc, Backend::Vaapi, Backend::X264}) {
        Probe p{b, {}};
        try {
            check(b, configs);
        } catch (const std::exception& e) {
            p.error = e.what();
            if (p.error.empty()) p.error = "failed";
            log::info(TARGET, "encoder {} unavailable: {}", name(b), p.error);
        }
        out.probes.push_back(std::move(p));
    }
    auto works = [&](Backend b) { return out.probes[size_t(b)].error.empty(); };
    if (wanted) {
        if (!works(*wanted)) fail(std::format("encoder {} doesn't work here: {}", name(*wanted), out.probes[size_t(*wanted)].error));
        out.backend = *wanted;
    } else if (works(Backend::Nvenc) || works(Backend::X264)) {
        out.backend = works(Backend::Nvenc) ? Backend::Nvenc : Backend::X264;
    } else {
        std::string why;
        for (auto& p : out.probes) why += std::format("\n  {}: {}", name(p.backend), p.error);
        fail("no H.264 encoder works on this PC:" + why +
             "\nNVIDIA needs its proprietary driver; without it, software encoding needs FFmpeg's libraries "
             "(libavcodec62 with libx264)." +
             (works(Backend::Vaapi) ? " VAAPI works here: try --encoder vaapi." : ""));
    }
    log::info(TARGET, "encoder: {}", name(out.backend));
    return out;
}

}  // namespace ld::video
