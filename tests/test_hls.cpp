#include <cmath>
#include <string>

#include "hls/hls.h"
#include "test.h"

using namespace ld::hls;
using ld::Bytes;
using ld::make_bytes;

namespace {

constexpr int64_t FPS = 60;
constexpr int64_t FRAME_TICKS = CLOCK / FPS;
constexpr uint32_t RATE = 48'000;

std::vector<std::span<const uint8_t>> packets(const std::vector<uint8_t>& out) {
    std::vector<std::span<const uint8_t>> ps;
    for (size_t i = 0; i < out.size(); i += TS_PACKET) ps.emplace_back(out.data() + i, TS_PACKET);
    return ps;
}

uint16_t pid(std::span<const uint8_t> p) { return uint16_t(((p[1] & 0x1F) << 8) | p[2]); }

// Payload bytes of a packet (after the adaptation field).
std::span<const uint8_t> payload(std::span<const uint8_t> p) { return (p[3] & 0x20) ? p.subspan(5 + p[4]) : p.subspan(4); }

std::vector<uint8_t> pes_of(const std::vector<uint8_t>& out) {
    std::vector<uint8_t> pes;
    for (auto p : packets(out)) {
        auto pl = payload(p);
        pes.insert(pes.end(), pl.begin(), pl.end());
    }
    return pes;
}

std::vector<int16_t> chunk() { return std::vector<int16_t>(AAC_FRAME * 2, 100); }

Micros ms(int64_t v) { return Micros(v * 1000); }

}  // namespace

TEST(crc_check_value) {
    std::string s = "123456789";
    CHECK_EQ(crc32_mpeg2({reinterpret_cast<const uint8_t*>(s.data()), s.size()}), 0x0376E6E7u);
}

TEST(tables_have_valid_crcs) {
    TsMuxer m;
    std::vector<uint8_t> out;
    m.write_tables(out);
    REQUIRE(out.size() % TS_PACKET == 0);
    auto ps = packets(out);
    REQUIRE(ps.size() == 2);
    CHECK_EQ(pid(ps[0]), 0);
    CHECK_EQ(pid(ps[1]), PMT_PID);
    for (auto p : ps) {
        CHECK_EQ(p[1] & 0x40, 0x40);  // payload unit start
        auto section = payload(p).subspan(1);
        size_t len = (size_t(section[1] & 0x0F) << 8) | section[2];
        // The CRC over a section including its own CRC is 0.
        CHECK_EQ(crc32_mpeg2(section.first(3 + len)), 0u);
    }
}

TEST(video_pes_round_trips) {
    TsMuxer m;
    std::vector<uint8_t> au(1000);
    for (size_t i = 0; i < au.size(); i++) au[i] = uint8_t(i);
    std::vector<uint8_t> out;
    m.write_video(out, 12345, true, au);
    REQUIRE(out.size() % TS_PACKET == 0);
    auto ps = packets(out);
    for (auto p : ps) CHECK(pid(p) == VIDEO_PID && p[0] == 0x47);
    // First packet: PUSI, adaptation field with RAI + PCR.
    CHECK_EQ(ps[0][1] & 0x40, 0x40);
    CHECK_EQ(ps[0][5] & 0x50, 0x50);
    int64_t pcr = (int64_t(ps[0][6]) << 25) | (int64_t(ps[0][7]) << 17) | (int64_t(ps[0][8]) << 9) | (int64_t(ps[0][9]) << 1) |
                  (int64_t(ps[0][10]) >> 7);
    CHECK_EQ(pcr, 12345 + PTS_BASE - PCR_LEAD);
    // Continuity counters count up.
    for (size_t i = 0; i < ps.size(); i++) CHECK_EQ(ps[i][3] & 0x0F, int(i & 0x0F));
    auto pes = pes_of(out);
    CHECK(pes[0] == 0 && pes[1] == 0 && pes[2] == 1 && pes[3] == 0xE0);
    const uint8_t* t = &pes[9];
    int64_t pts = (((int64_t(t[0]) >> 1) & 7) << 30) | (int64_t(t[1]) << 22) | ((int64_t(t[2]) >> 1) << 15) | (int64_t(t[3]) << 7) |
                  (int64_t(t[4]) >> 1);
    CHECK_EQ(pts, 12345 + PTS_BASE);
    CHECK(std::vector<uint8_t>(pes.begin() + 14, pes.end()) == au);
}

TEST(every_payload_size_packs_exactly) {
    // Sizes around the packet boundaries exercise 0, 1 and many stuffing bytes.
    for (size_t n : {1, 160, 161, 162, 169, 170, 171, 183, 184, 185, 350, 351, 352, 353, 400}) {
        TsMuxer m;
        std::vector<uint8_t> data(n, 0xAB), out;
        m.write_audio(out, 0, data);
        CHECK(out.size() % TS_PACKET == 0);
        auto pes = pes_of(out);
        CHECK_EQ(pes.size(), 14 + n);
        CHECK(std::vector<uint8_t>(pes.begin() + 14, pes.end()) == data);
    }
}

TEST(cuts_at_keyframes_on_the_grid) {
    Segmenter s(2 * CLOCK);
    std::vector<Finished> out;
    std::vector<uint8_t> adts(300, 0xFF), small(50, 1), frame(5000, 0);
    s.audio(0, adts);                       // before the first keyframe: dropped
    CHECK(!s.video(0, false, small));       // not a keyframe: dropped
    for (int64_t i = 1; i <= 6 * FPS; i++) {
        bool key = (i - 1) % (2 * FPS) == 0;
        s.audio(i * FRAME_TICKS, adts);
        if (auto f = s.video(i * FRAME_TICKS, key, frame)) out.push_back(std::move(*f));
    }
    REQUIRE(out.size() == 2);
    for (auto& f : out) {
        CHECK(std::abs(f.duration - 2.0) < 1e-9);
        CHECK_EQ(f.data->size() % 188, 0u);
        CHECK_EQ(int((*f.data)[0]), 0x47);
        CHECK((((*f.data)[1] & 0x1F) == 0 && (*f.data)[2] == 0));  // starts with the PAT
    }
}

TEST(playlist_lists_the_newest_and_keeps_a_few_more) {
    Playlist p(3, 2);
    CHECK_EQ(p.render(), std::string("#EXTM3U\n#EXT-X-VERSION:3\n#EXT-X-TARGETDURATION:2\n#EXT-X-MEDIA-SEQUENCE:0\n"));
    for (int i = 0; i < 10; i++) p.push({make_bytes({uint8_t(i)}), i == 9 ? 2.6 : 2.0});
    auto m = p.render();
    CHECK(m.find("#EXT-X-TARGETDURATION:3\n") != std::string::npos);
    CHECK(m.find("#EXT-X-MEDIA-SEQUENCE:7\n") != std::string::npos);
    CHECK(m.ends_with("#EXTINF:2.000000,\nseg7.ts\n#EXTINF:2.000000,\nseg8.ts\n#EXTINF:2.600000,\nseg9.ts\n"));
    auto three = p.get(3);  // left the list, still kept
    CHECK(three && *three == std::vector<uint8_t>{3});
    CHECK(!p.get(2));
    p.clear();
    CHECK(p.empty());
    CHECK_EQ(p.push({make_bytes({}), 2.0}), 10u);
}

TEST(segment_names) {
    CHECK(parse_segment_name("seg42.ts") == std::optional<uint64_t>(42));
    CHECK(!parse_segment_name("seg.ts"));
    CHECK(!parse_segment_name("x42.ts"));
}

TEST(steady_audio_is_timestamped_from_the_first_chunk) {
    AudioTrack t(RATE, 160'000);
    AudioTrack::Frames frames;
    for (int64_t i = 0; i < 100; i++) {
        auto f = t.push(chunk(), Micros(100'000 + (i + 1) * 21'333));
        frames.insert(frames.end(), f.begin(), f.end());
    }
    REQUIRE(frames.size() == 100);
    CHECK(t.inserted == 0 && t.dropped == 0);
    // Sample 0 at ~100 ms; frame 0 starts 2048 samples (42.67 ms) earlier.
    int64_t pts0 = frames[0].first;
    CHECK(std::abs(pts0 - (100'000 - 42'667) * 9 / 100) <= 2);
    // Then exactly 1920 ticks (1024 samples at 48 kHz) apart.
    for (size_t i = 1; i < frames.size(); i++) CHECK_EQ(frames[i].first - frames[i - 1].first, 1920);
}

TEST(gaps_get_silence_and_fast_clocks_lose_samples) {
    AudioTrack t(RATE, 160'000);
    t.push(chunk(), ms(21));
    // Nothing for a second: fill() generates silence up to ~now.
    auto filled = t.fill(ms(1021));
    CHECK(t.inserted > 45'000 && t.inserted < 48'000);
    CHECK(!filled.empty());
    // A chunk arriving far too early (clock running fast) is dropped.
    auto before = t.pos();
    t.push(chunk(), ms(700));
    CHECK_EQ(t.pos(), before);
    CHECK_EQ(t.dropped, uint64_t(AAC_FRAME));
}

TEST(no_audio_at_all_still_makes_a_track) {
    AudioTrack t(RATE, 160'000);
    CHECK(t.fill(ms(100)).empty());
    auto frames = t.fill(ms(2000));
    REQUIRE(frames.size() > 80);
    CHECK_EQ(frames[0].first, -2048 * CLOCK / int64_t(RATE));
}
