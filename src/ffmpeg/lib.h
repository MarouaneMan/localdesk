// FFmpeg (libavutil, libavcodec, libswscale), opened at runtime for PCs without NVIDIA.
//
// The headers we build against fix the ABI, so only the sonames of that major version are
// opened (libavcodec.so.62 for FFmpeg 8).
// Not a package dependency: without FFmpeg the server only offers NVENC.
#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/hwcontext.h>
#include <libavutil/opt.h>
#include <libswscale/swscale.h>
}

#include <string>

namespace ld::ff {

#define LD_FF_FUNCS(X)              \
    X(av_log_set_callback)          \
    X(av_strerror)                  \
    X(av_frame_alloc)               \
    X(av_frame_free)                \
    X(av_frame_unref)               \
    X(av_buffer_ref)                \
    X(av_buffer_unref)              \
    X(av_dict_set)                  \
    X(av_dict_free)                 \
    X(av_dict_get)                  \
    X(av_hwdevice_ctx_create)       \
    X(av_hwframe_ctx_alloc)         \
    X(av_hwframe_ctx_init)          \
    X(av_hwframe_get_buffer)        \
    X(av_hwframe_transfer_data)     \
    X(avcodec_find_encoder_by_name) \
    X(avcodec_alloc_context3)       \
    X(avcodec_free_context)         \
    X(avcodec_open2)                \
    X(avcodec_send_frame)           \
    X(avcodec_receive_packet)       \
    X(av_packet_alloc)              \
    X(av_packet_free)               \
    X(av_packet_unref)              \
    X(sws_alloc_context)            \
    X(sws_free_context)             \
    X(sws_scale_frame)

struct Lib {
#define LD_FF_FIELD(fn) decltype(&::fn) fn = nullptr;
    LD_FF_FUNCS(LD_FF_FIELD)
#undef LD_FF_FIELD
};

// The loaded libraries; throws ld::Error saying why they can't be used. Loaded once per
// process (later calls return the same table or the same error).
const Lib& lib();

// "Invalid argument" for an AVERROR code, plus FFmpeg's last error line on this thread if any
// (FFmpeg's own log is captured, not printed).
std::string error(int code);

// The last error FFmpeg logged on this thread, then cleared.
std::string take_log();

}  // namespace ld::ff
