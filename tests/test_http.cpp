#include <string>

#include "transport/http.h"
#include "server/web.h"
#include "test.h"

using namespace ld;

namespace {

// Reads from a string, collects what's written.
struct MemStream : tls::Stream {
    std::string in, out;
    size_t pos = 0;
    size_t read(std::span<uint8_t> buf) override {
        size_t n = std::min(buf.size(), in.size() - pos);
        std::copy_n(in.data() + pos, n, buf.data());
        pos += n;
        return n;
    }
    using Stream::write_all;
    void write_all(std::span<const uint8_t> buf) override { out.append(reinterpret_cast<const char*>(buf.data()), buf.size()); }
};

using Range = std::optional<std::pair<size_t, size_t>>;

}  // namespace

TEST(ranges) {
    CHECK(http::parse_range("bytes=0-1", 100) == Range({0, 1}));
    CHECK(http::parse_range("bytes=10-", 100) == Range({10, 99}));
    CHECK(http::parse_range("bytes=-10", 100) == Range({90, 99}));
    CHECK(http::parse_range("bytes=50-1000", 100) == Range({50, 99}));
    CHECK(!http::parse_range("bytes=100-", 100));
    CHECK(!http::parse_range("bytes=5-2", 100));
    CHECK(!http::parse_range("bytes=0-1,5-6", 100));
    CHECK(!http::parse_range("items=0-1", 100));
}

TEST(request_parsing_and_responses) {
    MemStream s;
    s.in = "GET /?x=1 HTTP/1.1\r\nHost: a\r\nRANGE: bytes=0-1\r\n\r\nGET /nope HTTP/1.1\r\n\r\n";
    http::Reader r(s);
    auto req = http::read_request(r);
    REQUIRE(req);
    CHECK((*req == http::Request{"GET", "/?x=1", "bytes=0-1", "a"}));
    CHECK_EQ(req->file(), std::string("/"));

    server::Site site(4433);
    site.respond(s, *req);
    CHECK(s.out.starts_with("HTTP/1.1 206 Partial Content\r\n"));
    CHECK(s.out.find("Content-Type: text/html") != std::string::npos);
    CHECK(s.out.ends_with("\r\n\r\n<!"));

    s.out.clear();
    req = http::read_request(r);
    REQUIRE(req);
    site.respond(s, *req);
    CHECK(s.out.starts_with("HTTP/1.1 404"));
    CHECK(!http::read_request(r));
}

TEST(page_carries_the_stream_port) {
    MemStream s;
    server::Site(14433).respond(s, http::Request{"GET", "/", std::nullopt, std::nullopt});
    CHECK(s.out.find(R"(name="localdesk-port" content="14433")") != std::string::npos);
    CHECK(s.out.find(R"(content="4433")") == std::string::npos);
}

TEST(websocket_upgrade_headers) {
    MemStream s;
    s.in = "GET /ws HTTP/1.1\r\nUpgrade: WebSocket\r\nSec-WebSocket-Key: abc==\r\nSec-WebSocket-Version: 13\r\n\r\n";
    http::Reader r(s);
    auto req = http::read_request(r);
    REQUIRE(req);
    CHECK_EQ(*req->upgrade, std::string("websocket"));
    CHECK_EQ(*req->ws_key, std::string("abc=="));
    CHECK_EQ(*req->ws_version, std::string("13"));
}

TEST(requests_with_a_body_are_refused) {
    for (const char* head : {"POST / HTTP/1.1\r\nContent-Length: 5\r\n\r\nGET /", "POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"}) {
        MemStream s;
        s.in = head;
        http::Reader r(s);
        bool threw = false;
        try {
            http::read_request(r);
        } catch (const std::exception&) {
            threw = true;
        }
        CHECK(threw);
    }
}

TEST(head_and_unsatisfiable_ranges) {
    MemStream s;
    std::string body = "hello";
    http::Request head{"HEAD", "/x", std::nullopt, std::nullopt};
    http::send(s, head, "text/plain", "no-cache", "", {reinterpret_cast<const uint8_t*>(body.data()), body.size()});
    CHECK(s.out.find("Content-Length: 5\r\n") != std::string::npos);
    CHECK(s.out.ends_with("\r\n\r\n"));
    s.out.clear();
    http::Request bad{"GET", "/x", "bytes=9-", std::nullopt};
    http::send(s, bad, "text/plain", "no-cache", "", {reinterpret_cast<const uint8_t*>(body.data()), body.size()});
    CHECK(s.out.starts_with("HTTP/1.1 416"));
    CHECK(s.out.find("Content-Range: bytes */5") != std::string::npos);
}

TEST(host_header_check) {
    for (auto ok : {"nox.home:8080", "192.168.1.11:8080", "[fe80::1]:8080", "nox"}) CHECK(http::valid_host(ok));
    for (auto bad : {"", "a/b", "a b", "x\r\nEvil: 1", "évil"}) CHECK(!http::valid_host(bad));
}
