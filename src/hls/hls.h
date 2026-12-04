// HLS pieces that don't touch the GPU or PipeWire: AAC encoding with timestamps (AudioTrack),
// an MPEG-TS muxer (TsMuxer), and cutting the muxed stream into segments with a live playlist
// (Segmenter, Playlist).
//
// Timestamps are 90 kHz ticks (MPEG-TS's clock) counted from when the pipeline started; the
// muxer adds PTS_BASE so they never go negative.
#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <optional>
#include <span>
#include <string>
#include <utility>
#include <vector>

#include "common/util.h"

struct AACENCODER;

namespace ld::hls {

// 90 kHz ticks per second.
inline constexpr int64_t CLOCK = 90'000;

// ---- AAC ----

// Samples per channel in one AAC frame.
inline constexpr size_t AAC_FRAME = 1024;

// AAC-LC, stereo, ADTS framing (what MPEG-TS carries), via libfdk-aac.
class AacEncoder {
public:
    AacEncoder(uint32_t sample_rate, uint32_t bitrate);
    ~AacEncoder();
    AacEncoder(const AacEncoder&) = delete;
    AacEncoder& operator=(const AacEncoder&) = delete;

    // Samples per channel the decoder's output lags the input by (priming): decoded sample j
    // is input sample j - delay.
    int64_t delay() const { return delay_; }

    // Encodes one frame (AAC_FRAME samples per channel, interleaved L, R) into one ADTS frame.
    std::span<const uint8_t> encode(std::span<const int16_t> input);

private:
    AACENCODER* enc_ = nullptr;
    std::vector<uint8_t> out_;
    int64_t delay_ = 0;
};

// ---- Audio timeline ----

using Micros = std::chrono::microseconds;

// How far the sample clock may run from the wall clock before it is corrected.
inline constexpr Micros MAX_DRIFT{150'000};
// With no audio at all for this long, silence is generated.
inline constexpr Micros SILENCE_AFTER{250'000};

// Puts captured audio on the pipeline's clock and encodes it to timestamped AAC frames.
//
// Sample k is taken to play at origin + k / rate. origin comes from the first chunk's arrival
// time. After that the sample count is the clock, with two corrections against the wall clock
// so audio stays with the video:
// - samples arrive more than MAX_DRIFT later than the count says (a gap: the output changed,
//   PipeWire stalled), or none arrive at all: silence fills up to now;
// - samples arrive more than MAX_DRIFT earlier (the sound card's clock runs fast against the
//   system clock): the excess is dropped.
//
// Times are durations since the pipeline started.
class AudioTrack {
public:
    using Frames = std::vector<std::pair<int64_t, std::vector<uint8_t>>>;

    AudioTrack(uint32_t rate, uint32_t bitrate);

    // Adds a chunk (interleaved L, R) that arrived at `received`; returns the AAC frames
    // completed, as (pts in 90 kHz ticks since start, ADTS frame).
    Frames push(std::span<const int16_t> samples, Micros received);
    // Call regularly: when audio stopped arriving, fills silence up to about `now`.
    Frames fill(Micros now);

    // Samples per channel inserted (gaps) and dropped (drift), for the logs.
    uint64_t inserted = 0, dropped = 0;
    // Samples per channel on the timeline (encoded + pending).
    uint64_t pos() const { return pos_; }

private:
    int64_t samples_to_us(int64_t n) const { return n * 1'000'000 / rate_; }
    int64_t us_to_samples(int64_t us) const { return us * rate_ / 1'000'000; }
    int64_t end_us(int64_t origin) const { return origin + samples_to_us(int64_t(pos_)); }
    void silence(size_t samples);
    Frames drain();

    AacEncoder enc_;
    int64_t rate_;
    std::optional<int64_t> origin_us_;
    uint64_t pos_ = 0;
    std::vector<int16_t> pending_;
    uint64_t frames_out_ = 0;
};

// ---- MPEG-TS ----

// Added to every timestamp so the stream starts at 10 s, not 0.
inline constexpr int64_t PTS_BASE = 10 * CLOCK;
inline constexpr int64_t PCR_LEAD = 63'000;  // 0.7 s
inline constexpr uint16_t PMT_PID = 0x1000;
inline constexpr uint16_t VIDEO_PID = 0x100;
inline constexpr uint16_t AUDIO_PID = 0x101;
inline constexpr size_t TS_PACKET = 188;

// MPEG-TS muxer for one program: H.264 video (PID 0x100, carries the PCR) and AAC audio in ADTS
// frames (PID 0x101). Enough for HLS: PAT/PMT at the start of every segment, one PES per video
// access unit (PTS only: no B-frames, so DTS = PTS), audio frames grouped into PES.
class TsMuxer {
public:
    // PAT and PMT, one packet each. Every segment starts with these.
    void write_tables(std::vector<uint8_t>& out);
    // One H.264 access unit (Annex B), pts in 90 kHz ticks since the pipeline started.
    void write_video(std::vector<uint8_t>& out, int64_t pts, bool keyframe, std::span<const uint8_t> au);
    // ADTS frames back to back; pts is the first one's.
    void write_audio(std::vector<uint8_t>& out, int64_t pts, std::span<const uint8_t> adts);

private:
    void section(std::vector<uint8_t>& out, uint16_t pid, std::vector<uint8_t> section);
    void write_pes(std::vector<uint8_t>& out, uint16_t pid, std::span<const uint8_t> pes, bool rai,
                   std::optional<int64_t> pcr);
    size_t packet(std::vector<uint8_t>& out, uint16_t pid, bool start, bool rai, std::optional<int64_t> pcr,
                  std::span<const uint8_t> payload);

    uint8_t cc_[4] = {};  // continuity counters: PAT, PMT, video, audio
};

// CRC-32/MPEG-2 (PSI sections).
uint32_t crc32_mpeg2(std::span<const uint8_t> data);

// ---- Segments ----

struct Finished {
    Bytes data;
    double duration = 0;  // seconds, from this segment's first video frame to the next one's
};

// Muxes video and audio into segments of about `target` (90 kHz ticks). A segment starts with
// PAT/PMT and a keyframe and ends before the next keyframe at least target / 2 after its start.
// The caller makes keyframes on a `target` grid, so segments are `target` long, except the
// first. Audio before the first keyframe is dropped.
class Segmenter {
public:
    explicit Segmenter(int64_t target) : target_(target) {}
    // Adds a video frame; returns the segment it completed, if any.
    std::optional<Finished> video(int64_t pts, bool keyframe, std::span<const uint8_t> au);
    // Adds one ADTS frame.
    void audio(int64_t pts, std::span<const uint8_t> adts);

private:
    void begin(int64_t pts);
    void flush_audio();

    TsMuxer mux_;
    int64_t target_;
    std::vector<uint8_t> buf_;
    std::optional<int64_t> start_;
    std::vector<uint8_t> audio_;
    int64_t audio_pts_ = 0;
};

// The last segments, and the playlist listing the newest `listed` of them. A few more than
// that are kept so a player fetching a segment that just left the list still gets it.
class Playlist {
public:
    // target: the segment duration asked for, in whole seconds.
    Playlist(size_t listed, uint64_t target) : listed_(listed), kept_(listed + 4), target_(target) {}

    uint64_t push(Finished f);
    // Forgets the segments (the pipeline stopped); numbering goes on, so names never repeat.
    void clear() { segments_.clear(); }
    size_t size() const { return segments_.size(); }
    bool empty() const { return segments_.empty(); }
    Bytes get(uint64_t seq) const;
    // The media playlist; segment URIs are seg<N>.ts, relative to the playlist.
    std::string render() const;

private:
    struct Segment {
        uint64_t seq;
        double duration;
        Bytes data;
    };
    std::deque<Segment> segments_;
    uint64_t next_seq_ = 0;
    size_t listed_, kept_;
    uint64_t target_;
};

// "seg<N>.ts" → N.
std::optional<uint64_t> parse_segment_name(std::string_view name);

}  // namespace ld::hls
