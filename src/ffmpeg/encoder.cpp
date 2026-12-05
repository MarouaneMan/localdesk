#include "ffmpeg/encoder.h"

#include <format>

#include "common/log.h"
#include "common/sync.h"
#include "ffmpeg/lib.h"

namespace ld::ff {
namespace {

constexpr const char* TARGET = "ffmpeg";

bool is_vaapi(video::Backend b) { return b == video::Backend::Vaapi; }
const char* codec_name(video::Backend b) { return is_vaapi(b) ? "h264_vaapi" : "libx264"; }

void set(AVDictionary** d, const char* key, const std::string& value) { lib().av_dict_set(d, key, value.c_str(), 0); }

}  // namespace

Encoder::Encoder(video::Backend backend, video::EncoderConfig config, std::chrono::nanoseconds idr_interval)
    : backend_(backend), config_(config), idr_interval_(idr_interval) {
    if (backend == video::Backend::Nvenc) fail("ff::Encoder is for VAAPI and x264");
}

Encoder::~Encoder() { close(); }

void Encoder::check(video::Backend backend, video::EncoderConfig config) {
    Encoder e(backend, config, std::chrono::nanoseconds::max());
    e.open(256, 256);
}

void Encoder::open(uint32_t w, uint32_t h) {
    const Lib& ff = lib();
    const auto& c = config_;
    const bool vaapi = is_vaapi(backend_);
    const bool quality = c.cq > 0;
    if (!c.fps || c.cq > 51 || (quality ? !c.max_bitrate : !c.bitrate)) {
        fail(std::format("bad encoder params (bitrate {}, max {}, cq {}, fps {})", c.bitrate, c.max_bitrate, c.cq, c.fps));
    }
    const AVCodec* codec = ff.avcodec_find_encoder_by_name(codec_name(backend_));
    if (!codec) fail(std::format("this FFmpeg has no {} encoder", codec_name(backend_)));

    if (vaapi) {
        // The first render node VAAPI can open (libva picks the driver for the GPU).
        int r = ff.av_hwdevice_ctx_create(&device_, AV_HWDEVICE_TYPE_VAAPI, nullptr, nullptr, 0);
        if (r < 0) fail("no VAAPI device: " + error(r));
        frames_ = ff.av_hwframe_ctx_alloc(device_);
        if (!frames_) fail("av_hwframe_ctx_alloc failed");
        auto* fc = reinterpret_cast<AVHWFramesContext*>(frames_->data);
        fc->format = AV_PIX_FMT_VAAPI;
        fc->sw_format = AV_PIX_FMT_NV12;
        fc->width = int(w);
        fc->height = int(h);
        fc->initial_pool_size = 4;
        r = ff.av_hwframe_ctx_init(frames_);
        if (r < 0) fail("VAAPI NV12 surfaces: " + error(r));
    }

    ctx_ = ff.avcodec_alloc_context3(codec);
    if (!ctx_) fail("avcodec_alloc_context3 failed");
    ctx_->width = int(w);
    ctx_->height = int(h);
    ctx_->time_base = {1, int(c.fps)};
    ctx_->framerate = {int(c.fps), 1};
    ctx_->pix_fmt = vaapi ? AV_PIX_FMT_VAAPI : AV_PIX_FMT_NV12;
    if (vaapi) ctx_->hw_frames_ctx = ff.av_buffer_ref(frames_);
    ctx_->profile = AV_PROFILE_H264_HIGH;
    ctx_->max_b_frames = 0;
    // What the slots hold (swscale's BT.709 limited range), written into the VUI.
    ctx_->color_range = AVCOL_RANGE_MPEG;
    ctx_->colorspace = AVCOL_SPC_BT709;
    ctx_->color_primaries = AVCOL_PRI_BT709;
    ctx_->color_trc = AVCOL_TRC_BT709;
    if (quality) {
        // Constant quality, capped, with a VBV of one second at the cap (as with NVENC: the
        // TV's Wi-Fi stalls on bursts).
        ctx_->rc_max_rate = c.max_bitrate;
        ctx_->rc_buffer_size = int(c.max_bitrate);
    } else {
        // CBR with a one-frame VBV, one reference frame.
        ctx_->bit_rate = c.bitrate;
        ctx_->rc_min_rate = c.bitrate;
        ctx_->rc_max_rate = c.bitrate;
        ctx_->rc_buffer_size = int(c.bitrate / c.fps);
        ctx_->refs = 1;
    }

    AVDictionary* opts = nullptr;
    Defer free_opts{[&] { ff.av_dict_free(&opts); }};
    if (vaapi) {
        // IDRs only on request; one frame in flight, so each packet comes out right away.
        ctx_->gop_size = 1 << 30;
        set(&opts, "async_depth", "1");
        set(&opts, "aud", "1");
        if (quality) {
            // The driver picks QVBR (quality target under a cap) if it has it, else VBR.
            ctx_->global_quality = int(c.cq);
            ctx_->bit_rate = int64_t(c.max_bitrate) * 3 / 4;
        } else {
            set(&opts, "rc_mode", "CBR");
        }
    } else {
        // zerolatency: no lookahead, no B-frames, sliced threads, so each frame's packet comes
        // out of its own encode call. veryfast: ~1-2 cores at 1080p60.
        set(&opts, "preset", "veryfast");
        set(&opts, "tune", "zerolatency");
        set(&opts, "forced-idr", "1");  // a forced keyframe is an IDR, with SPS/PPS in front
        if (quality) set(&opts, "crf", std::to_string(c.cq));
        // IDRs only on request (and the caller's interval); no scene-cut IDRs; AUD first.
        set(&opts, "x264-params", "keyint=infinite:scenecut=0:aud=1");
    }

    int r = ff.avcodec_open2(ctx_, codec, &opts);
    if (r < 0) fail(std::format("{} {}x{}: {}", codec_name(backend_), w, h, error(r)));
    for (const AVDictionaryEntry* e = nullptr; (e = ff.av_dict_get(opts, "", e, AV_DICT_IGNORE_SUFFIX));) {
        log::warn(TARGET, "{} ignored option {}={}", codec_name(backend_), e->key, e->value);
    }
    sw_ = ff.av_frame_alloc();
    hw_ = ff.av_frame_alloc();
    pkt_ = ff.av_packet_alloc();
    if (!sw_ || !hw_ || !pkt_) fail("out of memory");
    w_ = w;
    h_ = h;
    log::debug(TARGET, "{} {}x{}, {} {} bit/s (cq {}), {} fps", codec_name(backend_), w, h,
               quality ? "max" : "CBR", quality ? c.max_bitrate : c.bitrate, c.cq, c.fps);
}

void Encoder::close() {
    if (!ctx_ && !device_) return;
    const Lib& ff = lib();
    ff.av_packet_free(&pkt_);
    ff.av_frame_free(&hw_);
    ff.av_frame_free(&sw_);
    ff.avcodec_free_context(&ctx_);
    ff.av_buffer_unref(&frames_);
    ff.av_buffer_unref(&device_);
    w_ = h_ = 0;
}

video::Packet Encoder::encode(const video::Picture& picture, bool force_idr) {
    auto* pic = dynamic_cast<const MemPicture*>(&picture);
    if (!pic) fail("ff::Encoder got a picture that isn't in memory");
    const Lib& ff = lib();
    auto now = std::chrono::steady_clock::now();
    bool idr = force_idr || !last_idr_ || now - *last_idr_ >= idr_interval_;
    if (!ctx_ || pic->width() != w_ || pic->height() != h_) {
        close();
        open(pic->width(), pic->height());
        idr = true;
    }
    auto t0 = std::chrono::steady_clock::now();

    // The slot as an AVFrame, without a copy: libx264 copies it in avcodec_send_frame (it isn't
    // refcounted), VAAPI uploads it into a surface.
    sw_->format = AV_PIX_FMT_NV12;
    sw_->width = int(w_);
    sw_->height = int(h_);
    sw_->data[0] = const_cast<uint8_t*>(pic->y());
    sw_->data[1] = const_cast<uint8_t*>(pic->uv());
    sw_->linesize[0] = sw_->linesize[1] = pic->stride();
    Defer clear_sw{[&] { ff.av_frame_unref(sw_); }};
    AVFrame* in = sw_;
    if (is_vaapi(backend_)) {
        ff.av_frame_unref(hw_);
        int r = ff.av_hwframe_get_buffer(frames_, hw_, 0);
        if (r < 0) fail("VAAPI surface: " + error(r));
        r = ff.av_hwframe_transfer_data(hw_, sw_, 0);
        if (r < 0) fail("VAAPI upload: " + error(r));
        in = hw_;
    }
    in->pts = pts_++;
    in->pict_type = idr ? AV_PICTURE_TYPE_I : AV_PICTURE_TYPE_NONE;
    if (idr) in->flags |= AV_FRAME_FLAG_KEY;
    else in->flags &= ~AV_FRAME_FLAG_KEY;

    int r = ff.avcodec_send_frame(ctx_, in);
    if (r < 0) fail(std::format("{} encode: {}", codec_name(backend_), error(r)));
    r = ff.avcodec_receive_packet(ctx_, pkt_);
    if (r == AVERROR(EAGAIN)) fail(std::format("{} held the frame back (not one frame in, one out)", codec_name(backend_)));
    if (r < 0) fail(std::format("{} encode: {}", codec_name(backend_), error(r)));
    Defer unref{[&] { ff.av_packet_unref(pkt_); }};
    video::Packet packet{make_bytes({pkt_->data, pkt_->data + pkt_->size}), (pkt_->flags & AV_PKT_FLAG_KEY) != 0,
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count()};
    if (is_vaapi(backend_)) ff.av_frame_unref(hw_);  // the surface goes back to the pool
    if (packet.keyframe) last_idr_ = std::chrono::steady_clock::now();
    return packet;
}

}  // namespace ld::ff
