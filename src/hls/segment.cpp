#include <charconv>
#include <cmath>
#include <format>

#include "hls/hls.h"

namespace ld::hls {

// Audio is written as one PES per this many bytes at most (it also goes out before each video
// frame, so it's normally much less).
static constexpr size_t MAX_AUDIO_PES = 16 * 1024;

std::optional<Finished> Segmenter::video(int64_t pts, bool keyframe, std::span<const uint8_t> au) {
    std::optional<Finished> finished;
    if (!start_) {
        if (!keyframe) return std::nullopt;
        begin(pts);
    } else if (keyframe && pts - *start_ >= target_ / 2) {
        flush_audio();
        double duration = double(pts - *start_) / double(CLOCK);
        finished = Finished{make_bytes(std::move(buf_)), duration};
        buf_ = {};
        begin(pts);
    }
    flush_audio();
    mux_.write_video(buf_, pts, keyframe, au);
    return finished;
}

void Segmenter::audio(int64_t pts, std::span<const uint8_t> adts) {
    if (!start_) return;
    if (audio_.size() + adts.size() > MAX_AUDIO_PES) flush_audio();
    if (audio_.empty()) audio_pts_ = pts;
    audio_.insert(audio_.end(), adts.begin(), adts.end());
}

void Segmenter::begin(int64_t pts) {
    start_ = pts;
    buf_.reserve(4 << 20);
    mux_.write_tables(buf_);
}

void Segmenter::flush_audio() {
    if (!audio_.empty()) {
        mux_.write_audio(buf_, audio_pts_, audio_);
        audio_.clear();
    }
}

uint64_t Playlist::push(Finished f) {
    uint64_t seq = next_seq_++;
    // EXT-X-TARGETDURATION must be at least every EXTINF rounded, and must not shrink.
    target_ = std::max(target_, uint64_t(std::llround(f.duration)));
    segments_.push_back({seq, f.duration, std::move(f.data)});
    while (segments_.size() > kept_) segments_.pop_front();
    return seq;
}

Bytes Playlist::get(uint64_t seq) const {
    for (const auto& s : segments_) {
        if (s.seq == seq) return s.data;
    }
    return nullptr;
}

std::string Playlist::render() const {
    size_t skip = segments_.size() > listed_ ? segments_.size() - listed_ : 0;
    uint64_t first = skip < segments_.size() ? segments_[skip].seq : next_seq_;
    auto m = std::format("#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:{}\n#EXT-X-MEDIA-SEQUENCE:{}\n", target_, first);
    for (size_t i = skip; i < segments_.size(); i++) {
        m += std::format("#EXTINF:{:.6f},\nseg{}.ts\n", segments_[i].duration, segments_[i].seq);
    }
    return m;
}

std::optional<uint64_t> parse_segment_name(std::string_view name) {
    if (!name.starts_with("seg") || !name.ends_with(".ts")) return std::nullopt;
    auto digits = name.substr(3, name.size() - 6);
    uint64_t v = 0;
    auto [p, ec] = std::from_chars(digits.data(), digits.data() + digits.size(), v);
    if (digits.empty() || ec != std::errc{} || p != digits.data() + digits.size()) return std::nullopt;
    return v;
}

}  // namespace ld::hls
