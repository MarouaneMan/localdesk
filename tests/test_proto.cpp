#include <vector>

#include "h264/h264.h"
#include "proto/proto.h"
#include "proto/status.h"
#include "test.h"

using namespace ld::proto;
using Bytes = std::vector<uint8_t>;

static bool same(const ControlMsg& a, const ControlMsg& b) {
    return a.type == b.type && a.button == b.button && a.x == b.x && a.y == b.y;
}

TEST(control_round_trip) {
    ControlMsg k{ControlMsg::Type::RequestKeyframe};
    auto b = k.encode();
    CHECK(b == Bytes{0x01});
    auto d = ControlMsg::decode(b);
    REQUIRE(d);
    CHECK(same(d->first, k));
    CHECK_EQ(d->second, 1u);
    // Two messages back to back: decode reads only the first.
    Bytes two{0x01, 0x01};
    auto first = ControlMsg::decode(two);
    REQUIRE(first);
    CHECK_EQ(first->second, 1u);
    CHECK(!ControlMsg::decode(Bytes{}));
    CHECK_THROWS(ControlMsg::decode(Bytes{0x7f}));
}

TEST(click_round_trip) {
    ControlMsg m{ControlMsg::Type::Click, Button::Right, 0x1234, 65535};
    auto b = m.encode();
    CHECK(b == (Bytes{0x02, 1, 0x12, 0x34, 0xff, 0xff}));
    auto d = ControlMsg::decode(b);
    REQUIRE(d);
    CHECK(same(d->first, m));
    CHECK_EQ(d->second, 6u);
    CHECK(!ControlMsg::decode(std::span(b).first(4)));  // incomplete
    CHECK_THROWS(ControlMsg::decode(Bytes{0x02, 7, 0, 0, 0, 0}));
}

TEST(move_round_trip) {
    ControlMsg m{ControlMsg::Type::Move, Button::Left, 1, 0xabcd};
    auto b = m.encode();
    CHECK(b == (Bytes{0x03, 0, 1, 0xab, 0xcd}));
    auto d = ControlMsg::decode(b);
    REQUIRE(d);
    CHECK(same(d->first, m));
    CHECK_EQ(d->second, 5u);
    CHECK(!ControlMsg::decode(std::span(b).first(3)));
    auto s = ControlMsg::decode(Bytes{0x04});
    REQUIRE(s);
    CHECK(s->first.type == ControlMsg::Type::Suspend);
}

TEST(control_reader_splits_and_joins) {
    ControlReader r;
    std::vector<ControlMsg> got;
    auto on = [&](const ControlMsg& m) { got.push_back(m); };
    Bytes all{0x01, 0x02, 0, 0, 1, 0, 2, 0x03, 0, 5, 0, 6};
    r.feed(std::span(all).first(3), on);
    CHECK_EQ(got.size(), 1u);
    r.feed(std::span(all).subspan(3), on);
    REQUIRE(got.size() == 3);
    CHECK(got[1].type == ControlMsg::Type::Click && got[1].y == 2);
    CHECK(got[2].type == ControlMsg::Type::Move && got[2].x == 5 && got[2].y == 6);
}

TEST(header_round_trip) {
    FrameHeader h{true, 0xDEADBEEF, UINT64_MAX - 7, 300'000};
    auto e = h.encode();
    CHECK(FrameHeader::decode(e) == h);
    FrameHeader z{false, 0, 0, 0};
    CHECK(FrameHeader::decode(z.encode()) == z);
}

TEST(header_layout_is_big_endian) {
    auto b = FrameHeader{true, 1, 2, 3}.encode();
    CHECK(b[0] == VERSION && b[1] == 1 && b[2] == 0 && b[3] == 0);
    CHECK(b[4] == 0 && b[5] == 0 && b[6] == 0 && b[7] == 1);
    CHECK_EQ(int(b[15]), 2);
    CHECK_EQ(int(b[19]), 3);
}

TEST(header_rejects_bad_input) {
    Bytes five(5, VERSION);
    CHECK_THROWS(FrameHeader::decode(five));
    auto b = FrameHeader{false, 0, 0, 0}.encode();
    b[0] = 9;
    CHECK_THROWS(FrameHeader::decode(b));
}

TEST(status_json_round_trip) {
    ld::status::Snapshot s;
    s.version = 1;
    s.pid = 42;
    s.started = 1000;
    s.page = "https://x:8443";
    s.tv_running = true;
    s.sessions.push_back({7, "192.168.1.20", "WebSocket", 1001});
    s.tv_viewers.push_back({"192.168.1.30", 1002});
    auto back = ld::status::Snapshot::from_json(s.to_json());
    REQUIRE(back);
    CHECK(*back == s);
    CHECK(s.to_json().find('\n') == std::string::npos);
    CHECK(!ld::status::Snapshot::from_json("nope"));
    // The field names the tray reads.
    auto j = s.to_json();
    for (auto f : {"\"version\"", "\"pid\"", "\"started\"", "\"page\"", "\"tv\"", "\"tv_running\"", "\"sessions\"", "\"tv_viewers\"",
                   "\"remote\"", "\"transport\"", "\"since\"", "\"ip\""}) {
        CHECK(j.find(f) != std::string::npos);
    }
}

TEST(h264_split) {
    // AUD, SPS, PPS, IDR | AUD, non-IDR
    Bytes b{0, 0, 0, 1, 0x09, 0xf0, 0, 0, 0, 1, 0x67, 1, 0, 0, 0, 1, 0x68, 2, 0, 0, 0, 1, 0x65, 3,
            0, 0, 0, 1, 0x09, 0xf0, 0, 0, 0, 1, 0x41, 4};
    auto f = ld::h264::split_frames(b);
    REQUIRE(f.size() == 2);
    CHECK(f[0].key);
    CHECK(!f[1].key);
    CHECK_EQ(f[0].data.size() + f[1].data.size(), b.size());
}

TEST(control_log_round_trip) {
    ControlMsg m;
    m.type = ControlMsg::Type::Log;
    m.text = "decoder fell behind";
    auto b = m.encode();
    CHECK(!ControlMsg::decode(std::span(b).first(b.size() - 1)));  // incomplete
    auto d = ControlMsg::decode(b);
    CHECK(d && d->first == m && d->second == b.size());
    std::vector<uint8_t> big{0x05, 0xff, 0xff};
    bool threw = false;
    try {
        ControlMsg::decode(big);
    } catch (const DecodeError&) {
        threw = true;
    }
    CHECK(threw);
}
