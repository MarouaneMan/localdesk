#include "capture/audio.h"

#include <pipewire/pipewire.h>
#include <spa/buffer/buffer.h>
#include <spa/param/param.h>

#include <cstring>
#include <future>

#include "capture/capture.h"
#include "capture/params.h"
#include "common/log.h"
#include "common/util.h"

namespace ld::capture {
namespace {

constexpr const char* TARGET = "capture::audio";

struct State {
    pw_stream* stream = nullptr;
    pw_main_loop* loop = nullptr;
    AudioChunks out;
    ld_audio_info format{};
    bool have_format = false;
    bool logged = false;
};

void on_param_changed(void* data, uint32_t id, const spa_pod* param) {
    auto* st = static_cast<State*>(data);
    if (!param || id != SPA_PARAM_Format) return;
    if (ld_parse_audio(param, &st->format) == 0) {
        st->have_format = true;
        log::info(TARGET, "audio: {} {} Hz, {} channels", st->format.format_name, st->format.rate, st->format.channels);
    }
}

void on_process(void* data) {
    auto* st = static_cast<State*>(data);
    pw_buffer* b = pw_stream_dequeue_buffer(st->stream);
    if (!b) return;
    Defer requeue{[&] { pw_stream_queue_buffer(st->stream, b); }};
    spa_buffer* spa = b->buffer;
    if (!spa || spa->n_datas == 0) return;
    spa_data& d = spa->datas[0];
    if (!d.data || !d.chunk) return;
    uint32_t offset = d.chunk->offset, size = d.chunk->size;
    if (uint64_t(offset) + size > d.maxsize) return;
    if (!st->have_format || !st->format.s16le || st->format.channels != CHANNELS) {
        if (!st->logged) {
            log::warn(TARGET, "audio: unexpected format {} x{}, dropping", st->format.format_name ? st->format.format_name : "?",
                      st->format.channels);
            st->logged = true;
        }
        return;
    }
    std::vector<int16_t> samples(size / 2);
    std::memcpy(samples.data(), static_cast<uint8_t*>(d.data) + offset, samples.size() * 2);
    if (!st->out->push({std::move(samples), Clock::now()})) pw_main_loop_quit(st->loop);  // nobody listens any more
}

void on_quit(void* data, uint64_t) { pw_main_loop_quit(static_cast<pw_main_loop*>(data)); }

// Calls `ready` once the stream is connected, then runs until told to quit.
void run(const AudioChunks& out, const std::shared_ptr<QuitSignal>& quit, const std::function<void()>& ready) {
    pw_init(nullptr, nullptr);
    pw_main_loop* loop = pw_main_loop_new(nullptr);
    if (!loop) fail("pw_main_loop_new failed");
    Defer free_loop{[&] { pw_main_loop_destroy(loop); }};
    pw_context* context = pw_context_new(pw_main_loop_get_loop(loop), nullptr, 0);
    if (!context) fail("pw_context_new failed");
    Defer free_context{[&] { pw_context_destroy(context); }};
    pw_core* core = pw_context_connect(context, nullptr, 0);
    if (!core) fail_errno("connecting to PipeWire");
    Defer free_core{[&] { pw_core_disconnect(core); }};

    spa_source* q = pw_loop_add_event(pw_main_loop_get_loop(loop), on_quit, loop);
    {
        std::lock_guard lock(quit->m);
        quit->loop = pw_main_loop_get_loop(loop);
        quit->source = q;
        if (quit->requested) pw_loop_signal_event(quit->loop, q);
    }
    Defer forget_quit{[&] {
        std::lock_guard lock(quit->m);
        quit->loop = nullptr;
        quit->source = nullptr;
    }};

    // Declared before the stream so they outlive it: destroying a stream still listened to
    // calls back into them.
    State st;
    spa_hook listener{};

    pw_stream* stream = pw_stream_new(
        core, "localdesk-audio",
        pw_properties_new(PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Music",
                          // The default sink's monitor instead of the default source (microphone).
                          PW_KEY_STREAM_CAPTURE_SINK, "true", PW_KEY_NODE_NAME, "localdesk-audio", PW_KEY_APP_NAME,
                          "LocalDesk", nullptr));
    if (!stream) fail("pw_stream_new failed");
    Defer free_stream{[&] { pw_stream_destroy(stream); }};

    st.stream = stream;
    st.loop = loop;
    st.out = out;
    pw_stream_events events{};
    events.version = PW_VERSION_STREAM_EVENTS;
    events.state_changed = [](void*, pw_stream_state old, pw_stream_state state, const char*) {
        log::debug(TARGET, "audio stream state {} -> {}", pw_stream_state_as_string(old), pw_stream_state_as_string(state));
    };
    events.param_changed = on_param_changed;
    events.process = on_process;
    pw_stream_add_listener(stream, &listener, &events, &st);
    // Removed before the stream is destroyed, on every way out (throws included).
    Defer remove_listener{[&] { spa_hook_remove(&listener); }};

    uint8_t buf[1024];
    const spa_pod* pod = ld_audio_format(buf, sizeof buf, SAMPLE_RATE);
    if (pw_stream_connect(stream, PW_DIRECTION_INPUT, PW_ID_ANY,
                          pw_stream_flags(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS), &pod, 1) < 0) {
        fail("pw_stream_connect failed");
    }
    ready();
    pw_main_loop_run(loop);
    pw_stream_disconnect(stream);
}

}  // namespace

std::unique_ptr<AudioCapture> AudioCapture::start(AudioChunks out) {
    std::unique_ptr<AudioCapture> a(new AudioCapture);
    a->quit_ = std::make_shared<QuitSignal>();
    auto ready = std::make_shared<std::promise<void>>();
    auto fut = ready->get_future();
    a->thread_ = std::thread([out, quit = a->quit_, ready] {
        pthread_setname_np(pthread_self(), "audio");
        try {
            run(out, quit, [&] { ready->set_value(); });
        } catch (const std::exception& e) {
            log::warn(TARGET, "audio capture: {}", e.what());
            try {
                ready->set_exception(std::current_exception());
            } catch (const std::future_error&) {
            }
        }
    });
    try {
        fut.get();
    } catch (...) {
        a->thread_.join();
        throw;
    }
    return a;
}

AudioCapture::~AudioCapture() { stop(); }

void AudioCapture::stop() {
    quit_->request();
    if (thread_.joinable()) thread_.join();
}

}  // namespace ld::capture
