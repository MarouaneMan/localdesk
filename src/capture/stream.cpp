// The PipeWire stream, on its own thread. Offers DMA-BUF only (BGRx/BGRA with the modifiers EGL
// can import), fixates the modifier when GNOME leaves the choice to us, and copies each frame
// into a gpu slot (scaled to the slot size).

#include <pipewire/pipewire.h>
#include <spa/buffer/buffer.h>
#include <spa/param/param.h>

#include <format>
#include <future>

#include "capture/capture.h"
#include "capture/params.h"
#include "capture/stream.h"
#include "common/log.h"

namespace ld::capture {
namespace {

constexpr const char* TARGET = "capture::stream";

struct State {
    gpu::Importer* importer = nullptr;
    pw_stream* stream = nullptr;
    pw_main_loop* loop = nullptr;
    ld_video_info info{};
    bool streaming = false;  // a fixed DMA-BUF format was negotiated
    bool first_frame = true;
    bool verbose = false;
    Frames frames;
    Formats format;
    std::exception_ptr error;

    void fail(const std::string& msg) {
        log::warn(TARGET, "capture stopping: {}", msg);
        if (!error) error = std::make_exception_ptr(Error(msg));
        pw_main_loop_quit(loop);
    }
};

// fd of the first data plane of a buffer, if it's a DMA-BUF.
std::optional<int> first_fd(pw_buffer* buf) {
    if (!buf || !buf->buffer) return std::nullopt;
    spa_buffer* spa = buf->buffer;
    if (spa->n_datas == 0 || !spa->datas) return std::nullopt;
    const spa_data& d = spa->datas[0];
    if (d.type != SPA_DATA_DmaBuf) return std::nullopt;
    return int(d.fd);
}

void on_state_changed(void* data, pw_stream_state old, pw_stream_state state, const char* error) {
    auto* st = static_cast<State*>(data);
    log::debug(TARGET, "stream state {} -> {}", pw_stream_state_as_string(old), pw_stream_state_as_string(state));
    if (state == PW_STREAM_STATE_ERROR) st->fail(std::format("PipeWire stream error: {}", error ? error : "?"));
}

void on_param_changed(void* data, uint32_t id, const spa_pod* param) {
    auto* st = static_cast<State*>(data);
    if (!param || id != SPA_PARAM_Format) return;
    if (ld_parse_video(param, &st->info) != 0) return st->fail("could not parse the negotiated format");
    const auto& info = st->info;
    if (!info.has_modifier) return st->fail("GNOME negotiated a format without DMA-BUF modifier");

    if (info.fixation_required) {
        // GNOME left the choice to us: offer only one modifier, then a new Format arrives. The
        // list keeps our (EGL's) order, so the first is EGL's first choice.
        uint64_t choices[64];
        size_t n = ld_modifier_choices(param, choices, 64);
        if (n == 0) return st->fail("modifier fixation required but no choices in the format");
        uint64_t m = choices[0];
        if (st->verbose) log::info(TARGET, "fixating modifier {:#018x} ({} choices)", m, n);
        uint8_t buf[1024];
        const spa_pod* pod = ld_enum_format(buf, sizeof buf, info.format, &m, 1, info.width, info.height);
        if (pw_stream_update_params(st->stream, &pod, 1) < 0) st->fail("update_params (modifier) failed");
        return;
    }

    StreamFormat fmt{ld_video_format_name(info.format), info.width, info.height, info.modifier,
                     double(info.max_fps_num) / double(std::max<uint32_t>(info.max_fps_denom, 1))};
    log::info(TARGET, "negotiated {} {}x{} modifier {:#018x}, max {:.2f} fps", fmt.format, fmt.width, fmt.height,
              fmt.modifier, fmt.max_fps);
    st->format->set(fmt);
    st->streaming = true;

    uint8_t buf[256];
    const spa_pod* pod = ld_dmabuf_buffers(buf, sizeof buf);
    if (pw_stream_update_params(st->stream, &pod, 1) < 0) st->fail("update_params (buffers) failed");
}

void on_remove_buffer(void* data, pw_buffer* buf) {
    auto* st = static_cast<State*>(data);
    // fd numbers get reused by later buffers; drop our cached import.
    if (auto fd = first_fd(buf)) st->importer->forget(*fd);
}

void on_process(void* data) {
    auto* st = static_cast<State*>(data);
    // Keep only the newest buffer; older ones go straight back to GNOME.
    pw_buffer* newest = nullptr;
    while (pw_buffer* b = pw_stream_dequeue_buffer(st->stream)) {
        if (newest) pw_stream_queue_buffer(st->stream, newest);
        newest = b;
    }
    if (!newest) return;
    Defer requeue{[&] { pw_stream_queue_buffer(st->stream, newest); }};  // after the GL copy
    if (!st->streaming) return;
    spa_buffer* spa = newest->buffer;
    if (!spa || spa->n_datas == 0) return;
    const spa_data& d0 = spa->datas[0];
    if (d0.type != SPA_DATA_DmaBuf) return st->fail(std::format("got a buffer of type {}, expected DMA-BUF", d0.type));
    if (!d0.chunk || (d0.chunk->flags & SPA_CHUNK_FLAG_CORRUPTED) || d0.chunk->size == 0) return;

    gpu::Dmabuf buf{};
    buf.n_planes = int(std::min<uint32_t>(spa->n_datas, gpu::MAX_PLANES));
    buf.width = st->info.width;
    buf.height = st->info.height;
    buf.fourcc = st->info.format == ld_video_format_bgra() ? gpu::DRM_FORMAT_ARGB8888 : gpu::DRM_FORMAT_XRGB8888;
    buf.modifier = st->info.modifier;
    for (int i = 0; i < buf.n_planes; i++) {
        const spa_data& d = spa->datas[i];
        buf.fd[i] = int(d.fd);
        buf.offset[i] = d.chunk->offset;
        buf.stride[i] = uint32_t(d.chunk->stride);
    }
    if (st->first_frame && st->verbose) {
        log::info(TARGET, "first buffer: {} plane(s), stride {}, offset {}", buf.n_planes, buf.stride[0], buf.offset[0]);
    }
    st->first_frame = false;

    try {
        auto r = st->importer->import(buf);
        if (r.busy) {
            log::debug(TARGET, "all slots held by readers, frame dropped");
        } else {
            st->frames->set(FrameInfo{r.slot, r.seq, r.width, r.height, Clock::now()});
        }
    } catch (const std::exception& e) {
        st->fail(e.what());
    }
}

void on_quit(void* data, uint64_t) { pw_main_loop_quit(static_cast<pw_main_loop*>(data)); }

}  // namespace

void QuitSignal::request() {
    std::lock_guard lock(m);
    requested = true;
    if (loop && source) pw_loop_signal_event(loop, source);
}

void run_stream(const StreamSetup& setup) {
    // The GL and CUDA contexts become current on this thread.
    std::optional<std::pair<uint32_t, uint32_t>> size;
    if (!setup.size.native) size = {{setup.size.width, setup.size.height}};
    gpu::Importer importer(setup.verbose, size);

    struct Offer {
        uint32_t format;
        std::vector<uint64_t> mods;
    };
    std::vector<Offer> offers;
    for (auto [fmt, drm] : {std::pair{ld_video_format_bgrx(), gpu::DRM_FORMAT_XRGB8888},
                            std::pair{ld_video_format_bgra(), gpu::DRM_FORMAT_ARGB8888}}) {
        auto mods = importer.modifiers(drm);
        if (setup.verbose) log::info(TARGET, "EGL modifiers for {}: {} modifiers", ld_video_format_name(fmt), mods.size());
        if (!mods.empty()) offers.push_back({fmt, std::move(mods)});
    }
    if (offers.empty()) fail("EGL can't import any BGRx/BGRA modifier");

    pw_init(nullptr, nullptr);
    pw_main_loop* loop = pw_main_loop_new(nullptr);
    if (!loop) fail("pw_main_loop_new failed");
    Defer free_loop{[&] { pw_main_loop_destroy(loop); }};
    pw_context* context = pw_context_new(pw_main_loop_get_loop(loop), nullptr, 0);
    if (!context) fail("pw_context_new failed");
    Defer free_context{[&] { pw_context_destroy(context); }};
    pw_core* core = pw_context_connect_fd(context, setup.fd, nullptr, 0);
    if (!core) fail("connecting to the portal's PipeWire remote failed");
    Defer free_core{[&] { pw_core_disconnect(core); }};

    spa_source* quit = pw_loop_add_event(pw_main_loop_get_loop(loop), on_quit, loop);
    {
        std::lock_guard lock(setup.quit->m);
        setup.quit->loop = pw_main_loop_get_loop(loop);
        setup.quit->source = quit;
        if (setup.quit->requested) pw_loop_signal_event(setup.quit->loop, quit);
    }
    Defer forget_quit{[&] {
        std::lock_guard lock(setup.quit->m);
        setup.quit->loop = nullptr;
        setup.quit->source = nullptr;
    }};

    // Declared before the stream so they outlive it: destroying a stream still listened to
    // calls back into them.
    State st;
    spa_hook listener{};

    pw_stream* stream = pw_stream_new(core, "localdesk-capture",
                                      pw_properties_new(PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture",
                                                        PW_KEY_MEDIA_ROLE, "Screen", nullptr));
    if (!stream) fail("pw_stream_new failed");
    Defer free_stream{[&] { pw_stream_destroy(stream); }};

    st.importer = &importer;
    st.stream = stream;
    st.loop = loop;
    st.verbose = setup.verbose;
    st.frames = setup.frames;
    st.format = setup.format;
    pw_stream_events events{};
    events.version = PW_VERSION_STREAM_EVENTS;
    events.state_changed = on_state_changed;
    events.param_changed = on_param_changed;
    events.remove_buffer = on_remove_buffer;
    events.process = on_process;
    pw_stream_add_listener(stream, &listener, &events, &st);
    // Removed before the stream is destroyed, on every way out (throws included).
    Defer remove_listener{[&] { spa_hook_remove(&listener); }};

    std::vector<std::vector<uint8_t>> bufs;
    std::vector<const spa_pod*> params;
    for (const auto& o : offers) {
        bufs.emplace_back(4096);
        auto* pod = ld_enum_format(bufs.back().data(), bufs.back().size(), o.format, o.mods.data(), o.mods.size(), 0, 0);
        if (!pod) fail("format offer too large");
        params.push_back(pod);
    }
    if (pw_stream_connect(stream, PW_DIRECTION_INPUT, setup.node_id, PW_STREAM_FLAG_AUTOCONNECT, params.data(),
                          uint32_t(params.size())) < 0) {
        fail("pw_stream_connect failed");
    }

    setup.ready(importer.gpu());
    pw_main_loop_run(loop);
    pw_stream_disconnect(stream);
    if (st.error) std::rethrow_exception(st.error);
}

}  // namespace ld::capture
