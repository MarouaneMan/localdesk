#include "proto/proto.h"

#include <format>

namespace ld::proto {
namespace {

constexpr uint8_t FLAG_KEYFRAME = 1 << 0;
constexpr size_t CLICK_LEN = 6;  // type, button (0 left, 1 right), x u16, y u16
constexpr size_t MOVE_LEN = 5;   // type, x u16, y u16
constexpr size_t MAX_LOG = 1000;  // bytes of one log line

void put32(uint8_t* p, uint32_t v) {
    for (int i = 0; i < 4; i++) p[i] = uint8_t(v >> (24 - 8 * i));
}
uint32_t get32(const uint8_t* p) { return uint32_t(p[0]) << 24 | uint32_t(p[1]) << 16 | uint32_t(p[2]) << 8 | p[3]; }
uint16_t get16(const uint8_t* p) { return uint16_t(p[0] << 8 | p[1]); }

}  // namespace

std::array<uint8_t, HEADER_LEN> FrameHeader::encode() const {
    std::array<uint8_t, HEADER_LEN> b{};
    b[0] = VERSION;
    b[1] = keyframe ? FLAG_KEYFRAME : 0;
    put32(&b[4], seq);
    put32(&b[8], uint32_t(timestamp_us >> 32));
    put32(&b[12], uint32_t(timestamp_us));
    put32(&b[16], payload_len);
    return b;
}

FrameHeader FrameHeader::decode(std::span<const uint8_t> b) {
    if (b.size() < HEADER_LEN) throw DecodeError(std::format("header too short: {} < {} bytes", b.size(), HEADER_LEN));
    if (b[0] != VERSION) throw DecodeError(std::format("unsupported version {}, expected {}", b[0], VERSION));
    FrameHeader h;
    h.keyframe = b[1] & FLAG_KEYFRAME;
    h.seq = get32(&b[4]);
    h.timestamp_us = uint64_t(get32(&b[8])) << 32 | get32(&b[12]);
    h.payload_len = get32(&b[16]);
    return h;
}

UnknownControlMsg::UnknownControlMsg(uint8_t t)
    : std::runtime_error(std::format("unknown control message type 0x{:02x}", t)), type(t) {}

std::vector<uint8_t> ControlMsg::encode() const {
    switch (type) {
        case Type::Click:
            return {uint8_t(Type::Click), uint8_t(button), uint8_t(x >> 8), uint8_t(x), uint8_t(y >> 8), uint8_t(y)};
        case Type::Move:
            return {uint8_t(Type::Move), uint8_t(x >> 8), uint8_t(x), uint8_t(y >> 8), uint8_t(y)};
        case Type::Log: {
            size_t n = std::min<size_t>(text.size(), MAX_LOG);
            std::vector<uint8_t> b{uint8_t(Type::Log), uint8_t(n >> 8), uint8_t(n)};
            b.insert(b.end(), text.begin(), text.begin() + ptrdiff_t(n));
            return b;
        }
        default:
            return {uint8_t(type)};
    }
}

std::optional<std::pair<ControlMsg, size_t>> ControlMsg::decode(std::span<const uint8_t> b) {
    if (b.empty()) return std::nullopt;
    ControlMsg m;
    switch (b[0]) {
        case uint8_t(Type::RequestKeyframe):
            m.type = Type::RequestKeyframe;
            return std::pair{m, size_t(1)};
        case uint8_t(Type::Click):
            if (b.size() < CLICK_LEN) return std::nullopt;
            if (b[1] > 1) throw UnknownControlMsg(b[1]);
            m.type = Type::Click;
            m.button = Button(b[1]);
            m.x = get16(&b[2]);
            m.y = get16(&b[4]);
            return std::pair{m, CLICK_LEN};
        case uint8_t(Type::Move):
            if (b.size() < MOVE_LEN) return std::nullopt;
            m.type = Type::Move;
            m.x = get16(&b[1]);
            m.y = get16(&b[3]);
            return std::pair{m, MOVE_LEN};
        case uint8_t(Type::Suspend):
            m.type = Type::Suspend;
            return std::pair{m, size_t(1)};
        case uint8_t(Type::Log): {
            if (b.size() < 3) return std::nullopt;
            size_t n = get16(&b[1]);
            if (n > MAX_LOG) throw DecodeError(std::format("log line of {} bytes", n));
            if (b.size() < 3 + n) return std::nullopt;
            m.type = Type::Log;
            m.text.assign(b.begin() + 3, b.begin() + 3 + ptrdiff_t(n));
            return std::pair{m, 3 + n};
        }
        default:
            throw UnknownControlMsg(b[0]);
    }
}

}  // namespace ld::proto
