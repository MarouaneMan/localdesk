#include "transport/http.h"

#include <charconv>
#include <format>

#include "common/util.h"

namespace ld::http {
namespace {

// Request line + headers larger than this are refused.
constexpr size_t MAX_HEAD = 16 * 1024;

bool iequals(std::string_view a, std::string_view b) {
    if (a.size() != b.size()) return false;
    for (size_t i = 0; i < a.size(); i++) {
        if (std::tolower(static_cast<unsigned char>(a[i])) != std::tolower(static_cast<unsigned char>(b[i]))) return false;
    }
    return true;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

std::string lower(std::string_view s) {
    std::string o(s);
    for (char& c : o) c = char(std::tolower(static_cast<unsigned char>(c)));
    return o;
}

std::optional<size_t> parse_num(std::string_view s) {
    size_t v = 0;
    auto [p, ec] = std::from_chars(s.data(), s.data() + s.size(), v);
    if (s.empty() || ec != std::errc{} || p != s.data() + s.size()) return std::nullopt;
    return v;
}

}  // namespace

std::string Request::file() const {
    auto end = path.find_first_of("?#");
    return end == std::string::npos ? path : path.substr(0, end);
}

std::string Reader::read_line() {
    for (;;) {
        auto nl = buf_.find('\n', pos_);
        if (nl != std::string::npos) {
            std::string line = buf_.substr(pos_, nl + 1 - pos_);
            pos_ = nl + 1;
            if (pos_ > 4096) {
                buf_.erase(0, pos_);
                pos_ = 0;
            }
            return line;
        }
        uint8_t tmp[4096];
        size_t n = s_.read(tmp);
        if (n == 0) {
            std::string rest = buf_.substr(pos_);
            buf_.clear();
            pos_ = 0;
            return rest;
        }
        buf_.append(reinterpret_cast<char*>(tmp), n);
        if (buf_.size() - pos_ > MAX_HEAD) throw BadRequest("request head too large");
    }
}

std::optional<Request> read_request(Reader& r) {
    size_t total = 0;
    Request req;
    for (;;) {
        std::string line = r.read_line();
        total += line.size();
        if (total > MAX_HEAD) throw BadRequest("request head too large");
        if (line.empty()) {
            if (req.method.empty()) return std::nullopt;
            fail("connection closed mid-request");
        }
        std::string_view text = line;
        while (!text.empty() && (text.back() == '\n' || text.back() == '\r')) text.remove_suffix(1);
        if (req.method.empty()) {
            auto sp = text.find(' ');
            req.method = std::string(text.substr(0, sp));
            if (sp == std::string_view::npos) throw BadRequest("request line without a path");
            auto rest = text.substr(sp + 1);
            req.path = std::string(rest.substr(0, rest.find(' ')));
        } else if (text.empty()) {
            return req;
        } else if (auto colon = text.find(':'); colon != std::string_view::npos) {
            auto name = text.substr(0, colon);
            auto value = std::string(trim(text.substr(colon + 1)));
            if (iequals(name, "range")) req.range = value;
            else if (iequals(name, "host")) req.host = value;
            else if (iequals(name, "upgrade")) req.upgrade = lower(value);
            else if (iequals(name, "sec-websocket-key")) req.ws_key = value;
            else if (iequals(name, "sec-websocket-version")) req.ws_version = value;
            // Nothing here takes a body. Refusing one keeps its bytes from being read as the next
            // request on a keep-alive connection.
            else if (iequals(name, "transfer-encoding") || (iequals(name, "content-length") && value != "0")) {
                throw BadRequest("request with a body");
            }
        }
    }
}

void send(tls::Stream& w, const Request& req, std::string_view content_type, std::string_view cache, std::string_view extra,
          std::span<const uint8_t> body) {
    size_t len = body.size();
    std::string_view status = "200 OK";
    std::string range;
    auto part = body;
    if (req.range) {
        auto r = parse_range(*req.range, len);
        if (!r) return simple(w, "416 Range Not Satisfiable", std::format("Content-Range: bytes */{}\r\n", len));
        status = "206 Partial Content";
        part = body.subspan(r->first, r->second - r->first + 1);
        range = std::format("Content-Range: bytes {}-{}/{}\r\n", r->first, r->second, len);
    }
    auto head = std::format(
        "HTTP/1.1 {}\r\nContent-Type: {}\r\nContent-Length: {}\r\nAccept-Ranges: bytes\r\nCache-Control: {}\r\n{}{}\r\n", status,
        content_type, part.size(), cache, range, extra);
    if (req.method == "GET") {
        // One write for head and body when small, so the client gets them in one segment.
        if (part.size() <= 64 * 1024) {
            std::string all = head;
            all.append(reinterpret_cast<const char*>(part.data()), part.size());
            w.write_all(all);
        } else {
            w.write_all(head);
            w.write_all(part);
        }
    } else {
        w.write_all(head);
    }
}

void simple(tls::Stream& w, std::string_view status, std::string_view extra) {
    w.write_all(std::format("HTTP/1.1 {}\r\nContent-Length: 0\r\n{}\r\n", status, extra));
}

std::optional<std::pair<size_t, size_t>> parse_range(std::string_view value, size_t len) {
    if (!value.starts_with("bytes=")) return std::nullopt;
    auto spec = value.substr(6);
    if (spec.find(',') != std::string_view::npos || len == 0) return std::nullopt;
    auto dash = spec.find('-');
    if (dash == std::string_view::npos) return std::nullopt;
    auto a = trim(spec.substr(0, dash)), b = trim(spec.substr(dash + 1));
    size_t start, end;
    if (a.empty()) {
        auto n = parse_num(b);
        if (!n || *n == 0) return std::nullopt;
        start = len > *n ? len - *n : 0;
        end = len - 1;
    } else if (b.empty()) {
        auto s = parse_num(a);
        if (!s) return std::nullopt;
        start = *s;
        end = len - 1;
    } else {
        auto s = parse_num(a), e = parse_num(b);
        if (!s || !e) return std::nullopt;
        start = *s;
        end = std::min(*e, len - 1);
    }
    if (start <= end && start < len) return std::pair{start, end};
    return std::nullopt;
}

const char* content_type(std::string_view path) {
    auto dot = path.rfind('.');
    auto ext = dot == std::string_view::npos ? std::string_view{} : path.substr(dot + 1);
    if (ext == "html") return "text/html; charset=utf-8";
    if (ext == "js") return "text/javascript; charset=utf-8";
    if (ext == "css") return "text/css; charset=utf-8";
    if (ext == "json" || ext == "map") return "application/json";
    if (ext == "webmanifest") return "application/manifest+json";
    if (ext == "svg") return "image/svg+xml";
    if (ext == "png") return "image/png";
    if (ext == "ico") return "image/x-icon";
    if (ext == "mp4") return "video/mp4";
    if (ext == "wasm") return "application/wasm";
    return "application/octet-stream";
}

bool valid_host(std::string_view h) {
    if (h.empty() || h.size() > 255) return false;
    for (unsigned char b : h) {
        if (!std::isalnum(b) && std::string_view(".-:[]").find(char(b)) == std::string_view::npos) return false;
    }
    return true;
}

}  // namespace ld::http
