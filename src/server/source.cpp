#include "server/source.h"

#include <format>

#include "common/log.h"
#include "server/power.h"

namespace ld::server {
namespace {

constexpr const char* TARGET = "localdesk";
// A requested keyframe is sent at most this often; extra requests in between are merged.
constexpr auto MIN_KEYFRAME_GAP = std::chrono::milliseconds(200);
constexpr auto LOG_EVERY = std::chrono::seconds(5);

const Clock::time_point START = Clock::now();

// 0..65535 → 0.0..1.0
double unit(uint16_t v) { return double(v) / 65535.0; }

// Queued for the portal worker, so frames keep flowing.
void click(const std::optional<capture::Input>& input, proto::Button button, uint16_t x, uint16_t y) {
    if (!input) return log::debug(TARGET, "click ignored: no input (view only, or not the screen source)");
    input->click(button == proto::Button::Left ? capture::Button::Left : capture::Button::Right, unit(x), unit(y));
}

}  // namespace

uint64_t now_us() { return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - START).count()); }

bool Pacer::due() {
    auto now = Clock::now();
    if (now < next_) return false;
    next_ += period_;
    if (next_ <= now) {
        // Behind by a tick or more: skip the missed ones.
        auto missed = (now - next_) / period_ + 1;
        next_ += missed * period_;
    }
    return true;
}

void stream_session(transport::Session& session, Source& source, const Options& opts, const std::atomic<bool>& stop,
                    const std::shared_ptr<Wakeup>& wake) {
    auto remote = session.remote().to_string();
    auto control = session.controls();
    control->set_wakeup(wake);
    session.set_ready_wakeup(wake);
    source.attach(wake);

    bool keyframe_wanted = false;
    std::optional<Clock::time_point> last_forced;
    uint32_t seq = 0;
    auto last_log = Clock::now();
    std::optional<Clock::time_point> busy_since;
    while (!stop) {
        // Control messages first: they're small and a click shouldn't wait for a frame.
        while (auto msg = control->try_pop()) {
            switch (msg->type) {
                case proto::ControlMsg::Type::RequestKeyframe:
                    log::info(TARGET, "client requested a keyframe remote={} seq={}", remote, seq);
                    keyframe_wanted = true;
                    break;
                case proto::ControlMsg::Type::Click: click(opts.input, msg->button, msg->x, msg->y); break;
                case proto::ControlMsg::Type::Move:
                    if (opts.input) opts.input->move_to(unit(msg->x), unit(msg->y));
                    break;
                case proto::ControlMsg::Type::Log: {
                    // Client text: control characters out, so it can't fake log lines.
                    std::string line = msg->text;
                    for (char& ch : line) if (static_cast<unsigned char>(ch) < 0x20 || ch == 0x7f) ch = ' ';
                    log::info(TARGET, "page remote={}: {}", remote, line);
                    break;
                }
                case proto::ControlMsg::Type::Suspend:
                    if (opts.input) {
                        log::info(TARGET, "client asked to suspend the PC remote={}", remote);
                        std::thread(suspend).detach();
                    } else {
                        log::info(TARGET, "suspend ignored: no control (view only, or not the screen source) remote={}", remote);
                    }
                    break;
            }
        }
        // Pass a request on now, or when the gap since the last forced keyframe is over.
        std::optional<Clock::time_point> gap_end;
        if (last_forced) gap_end = *last_forced + MIN_KEYFRAME_GAP;
        if (keyframe_wanted && (!gap_end || *gap_end <= Clock::now())) {
            source.request_keyframe();
            keyframe_wanted = false;
            last_forced = Clock::now();
        }

        // The last frame is still going out: encode nothing now. When it's gone, poll() gives
        // the newest picture, so a slow link gets fewer frames, never old ones.
        if (session.busy()) {
            auto now = Clock::now();
            if (!busy_since) busy_since = now;
            if (now - *busy_since >= transport::STALLED) {
                fail(std::format("client took no frame for {}s (seq {})",
                                 std::chrono::duration_cast<std::chrono::seconds>(transport::STALLED).count(), seq));
            }
            auto until = *busy_since + transport::STALLED;
            if (keyframe_wanted && gap_end) until = std::min(until, *gap_end);
            wake->wait_until(until);
            continue;
        }
        busy_since.reset();

        if (auto frame = source.poll()) {
            proto::FrameHeader header{frame->keyframe, seq, now_us(), uint32_t(frame->payload->size())};
            bool chaos = opts.chaos_every > 0 && seq % opts.chaos_every == opts.chaos_every - 1;
            session.send_frame(header, frame->payload, chaos ? opts.chaos_delay : Clock::duration::zero());
            seq++;
            if (Clock::now() - last_log >= LOG_EVERY) {
                log::info(TARGET, "sent {} frames remote={}", seq, remote);
                last_log = Clock::now();
            }
            continue;
        }
        auto until = source.deadline();
        if (keyframe_wanted && gap_end) until = std::min(until, *gap_end);
        wake->wait_until(until);
    }
}

// ---- fake ----

namespace {

// Sizes roughly mimic H.264 at 60 fps: 20–80 KB per frame and a ~300 KB keyframe every 60
// frames. Byte i of frame n is (n + i) as u8.
class FakeSource final : public Source {
public:
    explicit FakeSource(uint32_t fps) : pacer_(fps) {}
    void attach(const std::shared_ptr<Wakeup>&) override {}
    Clock::time_point deadline() const override { return pacer_.next(); }
    void request_keyframe() override { force_key_ = true; }

    std::optional<Frame> poll() override {
        if (!pacer_.due()) return std::nullopt;
        bool key = force_key_ || since_key_ % KEYFRAME_INTERVAL == 0;
        if (key) since_key_ = 0;
        force_key_ = false;
        since_key_++;
        size_t len = key ? KEYFRAME_SIZE : MIN_SIZE + hash(n_) % (MAX_SIZE - MIN_SIZE);
        std::vector<uint8_t> payload(len);
        for (size_t i = 0; i < len; i++) payload[i] = uint8_t(n_ + uint32_t(i));
        n_++;
        return Frame{key, make_bytes(std::move(payload))};
    }

private:
    static constexpr uint32_t KEYFRAME_INTERVAL = 60;
    static constexpr size_t KEYFRAME_SIZE = 300'000, MIN_SIZE = 20'000, MAX_SIZE = 80'000;

    // Small deterministic hash so frame sizes vary without a random generator.
    static uint32_t hash(uint32_t x) {
        x ^= x >> 16;
        x *= 0x7feb352d;
        x ^= x >> 15;
        x *= 0x846ca68b;
        return x ^ (x >> 16);
    }

    uint32_t n_ = 0, since_key_ = 0;
    bool force_key_ = false;
    Pacer pacer_;
};

// A keyframe request jumps ahead to the file's next keyframe, like an encoder sending an IDR on
// demand.
class FileSource final : public Source {
public:
    FileSource(std::shared_ptr<const Clip> clip, uint32_t fps) : clip_(std::move(clip)), pacer_(fps) {
        // Start on a keyframe so the client can decode from the first frame.
        while (!clip_->frames[pos_].first) pos_++;
    }
    void attach(const std::shared_ptr<Wakeup>&) override {}
    Clock::time_point deadline() const override { return pacer_.next(); }

    std::optional<Frame> poll() override {
        if (!pacer_.due()) return std::nullopt;
        auto& [key, data] = clip_->frames[pos_];
        pos_ = (pos_ + 1) % clip_->frames.size();
        return Frame{key, data};
    }

    void request_keyframe() override {
        size_t n = clip_->frames.size(), from = pos_;
        // Every IDR in the file carries its SPS/PPS, so any keyframe is a safe restart point.
        size_t next = from;
        for (size_t i = 0; i < n; i++) {
            if (clip_->frames[(from + i) % n].first) {
                next = (from + i) % n;
                break;
            }
        }
        log::info(TARGET, "keyframe request: jumped from frame {} to keyframe {}", from, next);
        pos_ = next;
    }

private:
    std::shared_ptr<const Clip> clip_;
    size_t pos_ = 0;
    Pacer pacer_;
};

// An IDR this often even without requests.
constexpr auto IDR_INTERVAL = std::chrono::seconds(10);

class ScreenSource final : public Source {
public:
    ScreenSource(video::Slots slots, capture::Frames frames, uint32_t bitrate)
        : slots_(std::move(slots)),
          frames_(std::move(frames)),
          encoder_(slots_->open_encoder(video::EncoderConfig::low_latency(bitrate), IDR_INTERVAL)) {
        seen_ = frames_->version();
    }

    void attach(const std::shared_ptr<Wakeup>& w) override { frames_->subscribe(w); }
    Clock::time_point deadline() const override { return Clock::time_point::max(); }
    void request_keyframe() override { idr_now_ = true; }

    std::optional<Frame> poll() override {
        auto [latest, version] = frames_->get_versioned();
        // Encode the newest frame as an IDR now, without waiting for a new one (a new client, or
        // a keyframe request on an idle screen).
        bool fresh = version != seen_;
        if (!fresh && !(idr_now_ && latest)) {
            if (frames_->closed()) fail("screen capture stopped");
            return std::nullopt;
        }
        seen_ = version;
        // The newest slot, which may be newer than the notification; that's fine.
        auto frame = slots_->lock_latest();
        if (!frame) return std::nullopt;
        // Synchronous encode (a few ms); the slot is unlocked when `frame` goes.
        auto packet = encoder_->encode(*frame, idr_now_);
        idr_now_ = false;
        return Frame{packet.keyframe, packet.data};
    }

private:
    video::Slots slots_;
    capture::Frames frames_;
    std::unique_ptr<video::Encoder> encoder_;
    uint64_t seen_ = 0;
    bool idr_now_ = true;
};

}  // namespace

std::unique_ptr<Source> fake_source(uint32_t fps) { return std::make_unique<FakeSource>(fps); }

std::shared_ptr<const Clip> Clip::load(const std::filesystem::path& path) {
    std::string bytes = with_context("reading " + path.string(), [&] { return read_file(path); });
    auto clip = std::make_shared<Clip>();
    size_t keyframes = 0;
    for (auto& f : h264::split_frames({reinterpret_cast<const uint8_t*>(bytes.data()), bytes.size()})) {
        keyframes += f.key;
        clip->frames.emplace_back(f.key, make_bytes(std::move(f.data)));
    }
    if (keyframes == 0) fail(path.string() + ": no keyframes found (expected Annex B with AUDs)");
    log::info(TARGET, "loaded {}: {} frames, {} keyframes", path.string(), clip->frames.size(), keyframes);
    return clip;
}

std::unique_ptr<Source> file_source(std::shared_ptr<const Clip> clip, uint32_t fps) {
    return std::make_unique<FileSource>(std::move(clip), fps);
}

std::unique_ptr<Source> screen_source(video::Slots slots, capture::Frames frames, uint32_t bitrate) {
    return std::make_unique<ScreenSource>(std::move(slots), std::move(frames), bitrate);
}

}  // namespace ld::server
