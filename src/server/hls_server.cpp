#include "server/hls_server.h"

#include <netinet/tcp.h>
#include <sys/socket.h>

#include <format>

#include "capture/audio.h"
#include "common/fd.h"
#include "common/log.h"
#include "transport/http.h"

namespace ld::server {
namespace {

constexpr const char* TARGET = "localdesk::hls";
// Segment length, in seconds; the encoder makes an IDR this often.
constexpr uint64_t SEGMENT_SECS = 2;
// Segments in the playlist.
constexpr size_t LISTED = 3;
// The pipeline stops after this long without playlist or segment requests.
constexpr auto IDLE_STOP = std::chrono::seconds(30);
// A playlist request on a cold start waits for this many segments...
constexpr size_t START_SEGMENTS = 2;
// ...for at most this long.
constexpr auto START_TIMEOUT = std::chrono::seconds(15);
// After a pipeline failed, don't start another one for this long.
constexpr auto RESTART_GAP = std::chrono::seconds(5);
constexpr auto IDLE_TIMEOUT = std::chrono::seconds(30);
constexpr auto LOG_EVERY = std::chrono::seconds(10);

struct Stats {
    uint64_t frames = 0, last_idx = 0;
    Clock::time_point since = Clock::now();
    uint64_t window_frames = 0, bytes = 0, skipped = 0;
    double encode_ms = 0;

    void frame(uint64_t idx, size_t n, double ms) {
        if (frames > 0) skipped += idx - last_idx - 1;
        frames++;
        last_idx = idx;
        window_frames++;
        bytes += n;
        encode_ms += ms;
    }

    void log(const hls::AudioTrack& track) {
        double secs = std::chrono::duration<double>(Clock::now() - since).count();
        log::info(TARGET,
                  "tv: {:.1f} fps, {:.2f} Mbit/s, encode {:.1f} ms avg, {} frame slots skipped, audio: {} samples of silence "
                  "added, {} dropped",
                  double(window_frames) / secs, double(bytes) * 8.0 / secs / 1e6,
                  encode_ms / double(std::max<uint64_t>(window_frames, 1)), skipped, track.inserted, track.dropped);
        since = Clock::now();
        window_frames = bytes = 0;
        encode_ms = 0;
    }
};

}  // namespace

Hls::Hls(video::Slots slots, capture::Frames frames, std::shared_ptr<Status> status, HlsConfig cfg)
    : slots_(std::move(slots)), frames_(std::move(frames)), status_(std::move(status)), cfg_(cfg), playlist_(LISTED, SEGMENT_SECS), last_request_(Clock::now()) {}

Hls::~Hls() { shutdown(); }

void Hls::bind() {
    // Each connection's thread holds a reference, so a late request can't outlive us.
    acceptor_ = std::make_unique<Acceptor>(tcp_listen(cfg_.port, "the TV stream"), "tv", [this](Fd fd, SockAddr addr) {
        std::thread([self = shared_from_this(), fd = std::move(fd), addr]() mutable { self->connection(std::move(fd), addr); })
            .detach();
    });
    idler_ = std::thread([this] { idle_loop(); });
}

std::string Hls::url() const { return std::format("http://{}:{}/tv.m3u", local_name(), cfg_.port); }

void Hls::shutdown() {
    std::unique_ptr<Pipeline> p;
    bool first;
    {
        // With m_ held, so a request still being served can't start a new pipeline after this
        // (watching() checks quitting_ under m_).
        std::lock_guard lock(m_);
        first = !quitting_.exchange(true);
        p = std::move(pipeline_);
    }
    if (p) stop_pipeline(std::move(p));
    if (!first) return;
    acceptor_.reset();
    {
        std::lock_guard lock(idle_m_);  // the idler is waiting, not between its check and its wait
    }
    idle_cv_.notify_all();
    if (idler_.joinable()) idler_.join();
}

void Hls::idle_loop() {
    for (;;) {
        {
            std::unique_lock lock(idle_m_);
            if (idle_cv_.wait_for(lock, std::chrono::seconds(5), [&] { return quitting_.load(); })) return;
        }
        status_->tv_prune(IDLE_STOP);
        std::unique_ptr<Pipeline> p;
        {
            std::lock_guard lock(m_);
            if (!pipeline_ || Clock::now() - last_request_ < IDLE_STOP) continue;
            log::info(TARGET, "tv: nobody watching for {} s", IDLE_STOP.count());
            playlist_.clear();
            p = std::move(pipeline_);
        }
        stop_pipeline(std::move(p));
    }
}

void Hls::stop_pipeline(std::unique_ptr<Pipeline> p) {
    p->stop = true;
    if (p->thread.joinable()) p->thread.join();
}

void Hls::connection(Fd fd, SockAddr addr) {
    int one = 1;
    setsockopt(fd.get(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(IDLE_TIMEOUT);
    tls::set_timeouts(fd.get(), ms, ms);
    tls::TcpStream s(std::move(fd));
    http::Reader r(s);
    // Web players on other origins may fetch these too.
    constexpr std::string_view CORS = "Access-Control-Allow-Origin: *\r\n";
    try {
        for (;;) {
            auto req = http::read_request(r);
            if (!req) return;
            log::debug(TARGET, "tv request remote={} method={} path={}", addr.to_string(), req->method, req->path);
            if (req->method != "GET" && req->method != "HEAD") {
                http::simple(s, "405 Method Not Allowed", "Allow: GET, HEAD\r\n");
                continue;
            }
            std::string file = req->file();
            while (file.starts_with('/')) file.erase(0, 1);
            if (file == "stream.m3u8" || file.ends_with(".ts")) status_->tv_request(addr.ip());
            if (file == "stream.m3u8") {
                if (auto m = playlist()) {
                    http::send(s, *req, "application/vnd.apple.mpegurl", "no-cache", CORS,
                               {reinterpret_cast<const uint8_t*>(m->data()), m->size()});
                } else {
                    http::simple(s, "503 Service Unavailable", "Retry-After: 2\r\n");
                }
            } else if (file == "tv.m3u") {
                // The name the TV reached us by (TVs often can't resolve .local, so it may be an IP
                // or a router DNS name like nox.home); ours if it sent none.
                std::string host = req->host && http::valid_host(*req->host) ? *req->host : std::format("{}:{}", local_name(), cfg_.port);
                auto list = std::format("#EXTM3U\n#EXTINF:-1,My PC\nhttp://{}/stream.m3u8\n", host);
                http::send(s, *req, "audio/x-mpegurl", "no-cache", CORS, {reinterpret_cast<const uint8_t*>(list.data()), list.size()});
            } else {
                Bytes data;
                if (auto seq = hls::parse_segment_name(file)) data = segment(*seq);
                if (data) {
                    http::send(s, *req, "video/mp2t", "public, max-age=60", CORS, *data);
                } else {
                    http::simple(s, "404 Not Found", "");
                }
            }
        }
    } catch (const Timeout&) {
        // idle keep-alive
    } catch (const std::exception& e) {
        log::debug(TARGET, "tv: {} remote={}", e.what(), addr.to_string());
    }
}

// The playlist, starting the pipeline (and waiting for its first segments) if needed.
std::optional<std::string> Hls::playlist() {
    watching();
    std::unique_lock lock(m_);
    auto deadline = Clock::now() + START_TIMEOUT;
    if (segments_cv_.wait_until(lock, deadline, [&] { return playlist_.size() >= START_SEGMENTS; })) return playlist_.render();
    // Serve what there is rather than nothing, if anything.
    if (!playlist_.empty()) return playlist_.render();
    return std::nullopt;
}

Bytes Hls::segment(uint64_t seq) {
    watching();
    std::lock_guard lock(m_);
    return playlist_.get(seq);
}

// Someone is watching: note the time and make sure the pipeline runs.
void Hls::watching() {
    std::lock_guard lock(m_);
    if (quitting_) return;
    last_request_ = Clock::now();
    if (pipeline_ && !pipeline_->finished) return;
    if (last_start_ && Clock::now() - *last_start_ < RESTART_GAP) return;  // the last one just failed; don't spin
    if (pipeline_) {
        pipeline_->thread.join();  // already finished
        pipeline_.reset();
    }
    playlist_.clear();
    last_start_ = Clock::now();
    auto p = std::make_unique<Pipeline>();
    Pipeline* raw = p.get();
    p->thread = std::thread([this, raw] {
        pthread_setname_np(pthread_self(), "hls");
        log::info(TARGET, "tv: stream starting");
        status_->set_tv_running(true);
        try {
            run_pipeline(raw->stop);
            log::info(TARGET, "tv: stream stopped");
        } catch (const std::exception& e) {
            log::error(TARGET, "tv: stream failed: {}", e.what());
        }
        status_->set_tv_running(false);
        raw->finished = true;
    });
    pipeline_ = std::move(p);
}

// The pipeline thread: a frame every 1/fps (the newest captured one), audio drained between
// frames, segments published as they complete. Returns when `stop` is set.
void Hls::run_pipeline(const std::atomic<bool>& stop) {
    uint64_t fps = cfg_.fps;
    auto start = Clock::now();
    auto chunks = std::make_shared<Channel<capture::AudioChunk>>();
    // Without audio the stream still works (the track carries silence).
    std::unique_ptr<capture::AudioCapture> audio;
    try {
        audio = capture::AudioCapture::start(chunks);
    } catch (const std::exception& e) {
        log::warn(TARGET, "tv: no audio: {}", e.what());
    }
    hls::AudioTrack track(capture::SAMPLE_RATE, cfg_.audio_bitrate);
    auto encoder = slots_->open_encoder(video::EncoderConfig::quality(cfg_.cq, cfg_.max_bitrate, cfg_.fps),
                                       std::chrono::nanoseconds::max());  // IDRs come from the segment grid below
    hls::Segmenter segmenter(int64_t(SEGMENT_SECS) * hls::CLOCK);
    uint64_t gop = fps * SEGMENT_SECS;

    auto since_start = [&](Clock::time_point t) {
        return std::chrono::duration_cast<hls::Micros>(t > start ? t - start : Clock::duration::zero());
    };
    uint64_t next = 0;  // frame index on the fps grid
    Stats stats;
    const int64_t tick = int64_t(hls::CLOCK) / int64_t(fps);
    std::optional<int64_t> last_pts;
    uint64_t last_seq = 0;
    int64_t lag = 0;  // how far the last new picture's capture was behind its tick
    while (!stop) {
        auto due = start + std::chrono::nanoseconds(next * 1'000'000'000 / fps);
        if (due > Clock::now()) std::this_thread::sleep_until(due);
        auto now = Clock::now() - start;
        // Late (a slow encode): skip to the current slot rather than bursting to catch up.
        uint64_t idx = std::max<uint64_t>(next, uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(now).count()) * fps / 1'000'000'000);
        next = idx + 1;

        while (auto chunk = chunks->try_pop()) {
            for (auto& [pts, frame] : track.push(chunk->samples, since_start(chunk->received))) segmenter.audio(pts, frame);
        }
        for (auto& [pts, frame] : track.fill(std::chrono::duration_cast<hls::Micros>(now))) segmenter.audio(pts, frame);

        auto frame = slots_->lock_latest();
        if (!frame) continue;  // nothing captured yet
        // An IDR in the first frame of each segment-long window of the grid (also when that exact
        // slot was skipped).
        bool key = stats.frames == 0 || idx / gop != stats.last_idx / gop;
        // A new picture is stamped with when it was captured, like the audio, not with this tick:
        // the newest slot can be up to a couple of frames old, which put the picture behind
        // the sound by a varying number of frames. A repeat (still screen) keeps the last lag.
        int64_t tick_pts = int64_t(idx * uint64_t(hls::CLOCK) / fps);
        int64_t pts = tick_pts - lag;
        if (auto info = frames_->get(); info && info->seq == frame->seq() && frame->seq() != last_seq) {
            pts = since_start(info->captured_at).count() * hls::CLOCK / 1'000'000;
            lag = tick_pts - pts;
        }
        // Strictly increasing, at least half a frame apart.
        if (last_pts) pts = std::max(pts, *last_pts + tick / 2);
        last_pts = pts;
        last_seq = frame->seq();
        auto packet = encoder->encode(*frame, key);
        frame.reset();
        stats.frame(idx, packet.data->size(), packet.encode_ms);
        if (auto seg = segmenter.video(pts, packet.keyframe, *packet.data)) {
            uint64_t seq;
            {
                std::lock_guard lock(m_);
                seq = playlist_.push(std::move(*seg));
            }
            segments_cv_.notify_all();
            log::debug(TARGET, "tv: segment {}", seq);
        }
        if (Clock::now() - stats.since >= LOG_EVERY) stats.log(track);
    }
    if (audio) audio->stop();
}

}  // namespace ld::server
