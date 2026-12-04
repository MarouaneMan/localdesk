#include "hls/hls.h"

namespace ld::hls {

// Silence is generated up to this long before now, leaving room for samples in flight.
static constexpr Micros SILENCE_MARGIN{50'000};

AudioTrack::AudioTrack(uint32_t rate, uint32_t bitrate) : enc_(rate, bitrate), rate_(rate) {
    pending_.reserve(AAC_FRAME * 4);
}

AudioTrack::Frames AudioTrack::push(std::span<const int16_t> samples, Micros received) {
    int64_t n = int64_t(samples.size() / 2);
    int64_t received_us = received.count();
    if (!origin_us_) origin_us_ = received_us - n * 1'000'000 / rate_;
    int64_t origin = *origin_us_;
    // Positive: these samples arrive later than the timeline expects.
    int64_t lag = received_us - (end_us(origin) + samples_to_us(n));
    int64_t max = MAX_DRIFT.count();
    size_t skip = 0;
    if (lag > max) {
        int64_t gap = us_to_samples(lag);
        silence(size_t(gap));
        inserted += uint64_t(gap);
    } else if (lag < -max) {
        int64_t excess = std::min(us_to_samples(-lag), n);
        skip = size_t(excess) * 2;
        dropped += uint64_t(excess);
    }
    auto kept = samples.subspan(std::min(skip, samples.size()));
    pending_.insert(pending_.end(), kept.begin(), kept.end());
    pos_ += kept.size() / 2;
    return drain();
}

AudioTrack::Frames AudioTrack::fill(Micros now) {
    int64_t now_us = now.count();
    int64_t origin;
    if (origin_us_) {
        origin = *origin_us_;
    } else if (now >= SILENCE_AFTER * 2) {
        // No audio yet; start the timeline at the pipeline's start once it's clearly late.
        origin = *(origin_us_ = 0);
    } else {
        return {};
    }
    int64_t behind = now_us - end_us(origin);
    if (behind > SILENCE_AFTER.count()) {
        int64_t gap = us_to_samples(behind - SILENCE_MARGIN.count());
        silence(size_t(gap));
        inserted += uint64_t(gap);
    }
    return drain();
}

void AudioTrack::silence(size_t samples) {
    pending_.resize(pending_.size() + samples * 2, 0);
    pos_ += samples;
}

AudioTrack::Frames AudioTrack::drain() {
    int64_t origin = origin_us_.value_or(0);
    Frames out;
    size_t used = 0;
    while (pending_.size() - used >= AAC_FRAME * 2) {
        std::span<const int16_t> frame(pending_.data() + used, AAC_FRAME * 2);
        used += AAC_FRAME * 2;
        // Decoded frame i is input samples i*FRAME - delay ...
        int64_t first = int64_t(frames_out_) * int64_t(AAC_FRAME) - enc_.delay();
        int64_t pts = origin * CLOCK / 1'000'000 + first * CLOCK / rate_;
        auto data = enc_.encode(frame);
        frames_out_++;
        out.emplace_back(pts, std::vector<uint8_t>(data.begin(), data.end()));
    }
    pending_.erase(pending_.begin(), pending_.begin() + ptrdiff_t(used));
    return out;
}

}  // namespace ld::hls
