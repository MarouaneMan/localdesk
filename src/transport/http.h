// Minimal HTTP/1.1 for the page server, the TV stream and the WebSocket upgrade: GET and HEAD,
// keep-alive, and single byte ranges (Safari fetches <video> sources with Range and won't play
// them without a 206).
#pragma once

#include <optional>
#include <span>
#include <string>
#include <utility>

#include "common/util.h"
#include "transport/tls.h"

namespace ld::http {

// The client sent something we don't accept (too large, malformed, with a body).
struct BadRequest : Error {
    using Error::Error;
};

struct Request {
    std::string method, path;
    std::optional<std::string> range, host;
    // For the WebSocket upgrade (Upgrade is lowercased).
    std::optional<std::string> upgrade, ws_key, ws_version;

    // The path without query or fragment.
    std::string file() const;
    bool operator==(const Request&) const = default;
};

// Buffered line reading over a Stream.
class Reader {
public:
    explicit Reader(tls::Stream& s) : s_(s) {}
    // One line including "\n" (empty at end of stream).
    std::string read_line();

private:
    tls::Stream& s_;
    std::string buf_;
    size_t pos_ = 0;
};

// Reads one request head; nullopt if the connection closed before one started. Throws
// BadRequest for what we refuse, and the stream's errors.
std::optional<Request> read_request(Reader& r);

// Answers a GET or HEAD with `body` (or the part of it a Range asks for). `extra` is more header
// lines, each ending in \r\n.
void send(tls::Stream& w, const Request& req, std::string_view content_type, std::string_view cache, std::string_view extra,
          std::span<const uint8_t> body);
void simple(tls::Stream& w, std::string_view status, std::string_view extra);

// A single bytes= range as inclusive (start, end) within len; nullopt if unsatisfiable or not
// understood (multiple ranges included).
std::optional<std::pair<size_t, size_t>> parse_range(std::string_view value, size_t len);

const char* content_type(std::string_view path);

// A Host header we can put back into a URL: a name or IP (v6 in brackets) and maybe a port.
bool valid_host(std::string_view h);

}  // namespace ld::http
