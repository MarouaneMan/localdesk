#include <cassert>
#include <stdexcept>

#include "hls/hls.h"

namespace ld::hls {
namespace {

constexpr int64_t TS_MASK = (int64_t(1) << 33) - 1;  // 33-bit timestamps

size_t cc_index(uint16_t pid) {
    switch (pid) {
        case 0: return 0;
        case PMT_PID: return 1;
        case VIDEO_PID: return 2;
        default: return 3;
    }
}

// PES packet with a PTS. Video may leave the length 0 (unbounded) when it doesn't fit.
std::vector<uint8_t> pes(uint8_t stream_id, int64_t pts, std::span<const uint8_t> data, bool video) {
    std::vector<uint8_t> p;
    p.reserve(data.size() + 14);
    p.insert(p.end(), {0x00, 0x00, 0x01, stream_id});
    size_t len = 3 + 5 + data.size();
    if (len > 0xFFFF) {
        if (!video) throw std::logic_error("audio PES too large");
        len = 0;
    }
    p.push_back(uint8_t(len >> 8));
    p.push_back(uint8_t(len));
    // '10', data_alignment_indicator; PTS only; 5 header bytes.
    p.insert(p.end(), {0x84, 0x80, 0x05});
    uint64_t t = uint64_t(pts & TS_MASK);
    p.insert(p.end(), {uint8_t(0x21 | ((t >> 29) & 0x0E)), uint8_t(t >> 22), uint8_t(((t >> 14) & 0xFE) | 1),
                       uint8_t(t >> 7), uint8_t(((t << 1) & 0xFE) | 1)});
    p.insert(p.end(), data.begin(), data.end());
    return p;
}

}  // namespace

uint32_t crc32_mpeg2(std::span<const uint8_t> data) {
    uint32_t crc = 0xFFFFFFFF;
    for (uint8_t b : data) {
        crc ^= uint32_t(b) << 24;
        for (int i = 0; i < 8; i++) crc = crc & 0x80000000 ? (crc << 1) ^ 0x04C11DB7 : crc << 1;
    }
    return crc;
}

void TsMuxer::write_tables(std::vector<uint8_t>& out) {
    // PAT: program 1 -> PMT_PID.
    std::vector<uint8_t> pat{0x00, 0xB0, 0, 0x00, 0x01, 0xC1, 0x00, 0x00};
    pat.insert(pat.end(), {0x00, 0x01, uint8_t(0xE0 | (PMT_PID >> 8)), uint8_t(PMT_PID)});
    section(out, 0, std::move(pat));
    // PMT: PCR on the video PID; H.264 (0x1B) and ADTS AAC (0x0F).
    std::vector<uint8_t> pmt{0x02, 0xB0, 0, 0x00, 0x01, 0xC1, 0x00, 0x00};
    pmt.insert(pmt.end(), {uint8_t(0xE0 | (VIDEO_PID >> 8)), uint8_t(VIDEO_PID), 0xF0, 0x00});
    for (auto [type, pid] : {std::pair<uint8_t, uint16_t>{0x1B, VIDEO_PID}, {0x0F, AUDIO_PID}}) {
        pmt.insert(pmt.end(), {type, uint8_t(0xE0 | (pid >> 8)), uint8_t(pid), 0xF0, 0x00});
    }
    section(out, PMT_PID, std::move(pmt));
}

// `s` without its length (bytes 1..3 are filled in here) and CRC.
void TsMuxer::section(std::vector<uint8_t>& out, uint16_t pid, std::vector<uint8_t> s) {
    size_t len = s.size() - 3 + 4;  // after the length field, CRC included
    s[1] = uint8_t(0xB0 | (len >> 8));
    s[2] = uint8_t(len);
    uint32_t crc = crc32_mpeg2(s);
    s.insert(s.end(), {uint8_t(crc >> 24), uint8_t(crc >> 16), uint8_t(crc >> 8), uint8_t(crc)});
    std::vector<uint8_t> payload{0x00};  // pointer field
    payload.insert(payload.end(), s.begin(), s.end());
    payload.resize(TS_PACKET - 4, 0xFF);
    packet(out, pid, true, false, std::nullopt, payload);
}

void TsMuxer::write_video(std::vector<uint8_t>& out, int64_t pts, bool keyframe, std::span<const uint8_t> au) {
    pts += PTS_BASE;
    auto p = pes(0xE0, pts, au, true);
    write_pes(out, VIDEO_PID, p, keyframe, pts - PCR_LEAD);
}

void TsMuxer::write_audio(std::vector<uint8_t>& out, int64_t pts, std::span<const uint8_t> adts) {
    auto p = pes(0xC0, pts + PTS_BASE, adts, false);
    write_pes(out, AUDIO_PID, p, false, std::nullopt);
}

void TsMuxer::write_pes(std::vector<uint8_t>& out, uint16_t pid, std::span<const uint8_t> p, bool rai,
                        std::optional<int64_t> pcr) {
    bool first = true;
    while (!p.empty()) {
        size_t n = first ? packet(out, pid, true, rai, pcr, p) : packet(out, pid, false, false, std::nullopt, p);
        p = p.subspan(n);
        first = false;
    }
}

// Writes one 188-byte packet with as much of `payload` as fits (stuffing the adaptation field
// when it's short); returns how much was used.
size_t TsMuxer::packet(std::vector<uint8_t>& out, uint16_t pid, bool start, bool rai, std::optional<int64_t> pcr,
                       std::span<const uint8_t> payload) {
    std::vector<uint8_t> af;  // adaptation field after its length byte
    if (rai || pcr) {
        af.push_back(uint8_t((rai ? 0x40 : 0) | (pcr ? 0x10 : 0)));
        if (pcr) {
            uint64_t base = uint64_t(*pcr & TS_MASK);
            af.insert(af.end(), {uint8_t(base >> 25), uint8_t(base >> 17), uint8_t(base >> 9), uint8_t(base >> 1),
                                 uint8_t(((base & 1) << 7) | 0x7E), 0x00});
        }
    }
    bool has_af = !af.empty();
    size_t room = TS_PACKET - 4 - (has_af ? 1 + af.size() : 0);
    size_t n = std::min(room, payload.size());
    size_t stuffing = room - n;
    bool with_af = has_af || stuffing > 0;
    if (has_af) {
        af.resize(af.size() + stuffing, 0xFF);
    } else if (stuffing >= 2) {
        af.push_back(0x00);  // no flags
        af.resize(stuffing - 1, 0xFF);
    }  // stuffing == 1: an adaptation field of length 0

    uint8_t& cc = cc_[cc_index(pid)];
    uint8_t control = with_af ? 0x30 : 0x10;
    out.insert(out.end(), {0x47, uint8_t((start ? 0x40 : 0) | ((pid >> 8) & 0x1F)), uint8_t(pid), uint8_t(control | cc)});
    cc = (cc + 1) & 0x0F;
    if (with_af) {
        out.push_back(uint8_t(af.size()));
        out.insert(out.end(), af.begin(), af.end());
    }
    out.insert(out.end(), payload.begin(), payload.begin() + ptrdiff_t(n));
    assert(out.size() % TS_PACKET == 0);
    return n;
}

}  // namespace ld::hls
