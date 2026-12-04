// Wire format shared by the server and the web client (web/src/protocol.ts).
//
// Each frame travels on its own unidirectional WebTransport stream (or one WebSocket
// message): a fixed 20-byte header, then payload_len bytes of payload.
//
//   offset size field
//        0    1 version      (= VERSION)
//        1    1 flags        (bit 0 = keyframe)
//        2    2 reserved     (0)
//        4    4 seq          frame counter, +1 per frame
//        8    8 timestamp_us when the frame was produced, server monotonic clock
//       16    4 payload_len
//
// All integers are big-endian. Only differences between timestamps are meaningful; the
// client never needs the server's absolute time.
//
// The client also opens one bidirectional stream for control messages (ControlMsg). Each
// message starts with a type byte; RequestKeyframe is that byte alone.
#pragma once

#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <stdexcept>
#include <utility>
#include <vector>

namespace ld::proto {

inline constexpr uint8_t VERSION = 1;
inline constexpr size_t HEADER_LEN = 20;

struct FrameHeader {
    bool keyframe = false;
    uint32_t seq = 0;
    uint64_t timestamp_us = 0;
    uint32_t payload_len = 0;

    std::array<uint8_t, HEADER_LEN> encode() const;
    // Throws DecodeError.
    static FrameHeader decode(std::span<const uint8_t> b);
    bool operator==(const FrameHeader&) const = default;
};

struct DecodeError : std::runtime_error {
    using std::runtime_error::runtime_error;
};

enum class Button : uint8_t { Left = 0, Right = 1 };

// Client → server messages on the control stream.
struct ControlMsg {
    enum class Type : uint8_t {
        // The client can't decode until it gets a keyframe.
        RequestKeyframe = 0x01,
        // A click at a point of the picture: x, y from 0 (left/top) to 65535 (right/bottom).
        Click = 0x02,
        // Move the pointer to a point of the picture (same scale as Click).
        Move = 0x03,
        // Suspend the PC (the client asked the user to confirm).
        Suspend = 0x04,
        // A line of the page's log, for the server's log: u16 length, then UTF-8.
        Log = 0x05,
    };
    Type type = Type::RequestKeyframe;
    Button button = Button::Left;
    uint16_t x = 0, y = 0;
    std::string text;  // Log

    std::vector<uint8_t> encode() const;
    // One message from the start of `b` and the bytes it used, or nullopt if `b` doesn't hold a
    // whole message yet. Throws UnknownControlMsg.
    static std::optional<std::pair<ControlMsg, size_t>> decode(std::span<const uint8_t> b);
    bool operator==(const ControlMsg&) const = default;
};

struct UnknownControlMsg : std::runtime_error {
    explicit UnknownControlMsg(uint8_t t);
    uint8_t type;
};

// Feeds bytes in, hands complete control messages out (for stream transports).
class ControlReader {
public:
    // Appends `data`; calls `on(msg)` for each complete message. Throws UnknownControlMsg.
    template <class F>
    void feed(std::span<const uint8_t> data, F&& on) {
        buf_.insert(buf_.end(), data.begin(), data.end());
        size_t used = 0;
        while (auto m = ControlMsg::decode(std::span(buf_).subspan(used))) {
            used += m->second;
            on(m->first);
        }
        buf_.erase(buf_.begin(), buf_.begin() + static_cast<ptrdiff_t>(used));
    }

private:
    std::vector<uint8_t> buf_;
};

}  // namespace ld::proto
