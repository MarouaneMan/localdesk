#include "ffmpeg/lib.h"

#include <dlfcn.h>

#include <cstdarg>
#include <cstdio>
#include <format>
#include <utility>

#include "common/log.h"
#include "common/util.h"

namespace ld::ff {
namespace {

constexpr const char* TARGET = "ffmpeg";

#define LD_STR_(x) #x
#define LD_STR(x) LD_STR_(x)

thread_local std::string last_error;

// FFmpeg's log: warnings and errors kept per thread for our messages, everything at debug.
void on_log(void*, int level, const char* fmt, va_list ap) {
    if (level > AV_LOG_VERBOSE) return;
    char buf[512];
    vsnprintf(buf, sizeof buf, fmt, ap);
    std::string line(buf);
    while (!line.empty() && (line.back() == '\n' || line.back() == '\r')) line.pop_back();
    if (line.empty()) return;
    if (level <= AV_LOG_WARNING) last_error = line;
    log::debug(TARGET, "{}", line);
}

struct Loaded {
    Lib lib;
    std::string error;  // empty when usable
};

Loaded load() {
    Loaded out;
    // The sonames of the headers' major versions: the structs we touch (AVCodecContext,
    // AVFrame) are laid out per major version, and a soname only ever holds one.
    const char* names[] = {
        "libavutil.so." LD_STR(LIBAVUTIL_VERSION_MAJOR),
        "libavcodec.so." LD_STR(LIBAVCODEC_VERSION_MAJOR),
        "libswscale.so." LD_STR(LIBSWSCALE_VERSION_MAJOR),
    };
    void* handles[3] = {};
    for (size_t i = 0; i < 3; i++) {
        handles[i] = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
        if (!handles[i]) {
            const char* e = dlerror();
            out.error = std::format("{} not found ({}); install FFmpeg {}.x (libavcodec{}) for VAAPI/x264",
                                    names[i], e ? e : "?", LIBAVCODEC_VERSION_MAJOR - 54,
                                    LIBAVCODEC_VERSION_MAJOR);
            return out;
        }
    }
    auto sym = [&](const char* name) -> void* {
        for (void* h : handles)
            if (void* p = dlsym(h, name)) return p;
        return nullptr;
    };
#define LD_FF_LOAD(fn)                                                       \
    out.lib.fn = reinterpret_cast<decltype(&::fn)>(sym(#fn));               \
    if (!out.lib.fn) {                                                       \
        out.error = std::format("{} missing in FFmpeg's libraries", #fn);    \
        return out;                                                          \
    }
    LD_FF_FUNCS(LD_FF_LOAD)
#undef LD_FF_LOAD

    out.lib.av_log_set_callback(on_log);
    return out;
}

}  // namespace

const Lib& lib() {
    static Loaded loaded = load();
    if (!loaded.error.empty()) fail(loaded.error);
    return loaded.lib;
}

std::string take_log() { return std::exchange(last_error, {}); }

std::string error(int code) {
    char buf[128] = "?";
    lib().av_strerror(code, buf, sizeof buf);
    std::string out = buf;
    if (auto detail = take_log(); !detail.empty()) out += " (" + detail + ")";
    return out;
}

}  // namespace ld::ff
