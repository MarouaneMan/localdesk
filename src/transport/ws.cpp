// WebSocket over TLS (TCP), for browsers whose WebTransport can't stream for long: iOS WebKit
// never tops up QUIC's connection flow-control credit, so a WebTransport session freezes after
// ~16 MiB.
//
// Same messages as WebTransport: each frame is one binary message (20-byte header + payload);
// the client sends control messages as binary messages. TCP keeps frames in order, so the
// client never sees them out of order (a lost packet delays everything behind it instead).
//
// One thread per connection does all the socket I/O (OpenSSL can't read and write one
// connection from two threads): it polls the socket and an eventfd that send_frame pokes.

#include "transport/ws.h"

#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <deque>
#include <format>

#include "common/log.h"

namespace ld::transport {
namespace {

constexpr const char* TARGET = "transport::ws";
// TLS + WebSocket handshake must finish within this.
constexpr auto HANDSHAKE_TIMEOUT = std::chrono::seconds(10);
// Frames queued for the socket. When it's full the client isn't reading (or the network can't
// keep up) and send_frame waits, up to the stall limit.
constexpr size_t QUEUE = 16;
// Largest message accepted from the client (control messages are a few bytes).
constexpr size_t MAX_MESSAGE = 64 * 1024;

std::string lower(std::string_view s) {
    std::string o(s);
    std::ranges::transform(o, o.begin(), [](unsigned char c) { return char(std::tolower(c)); });
    return o;
}

std::string_view trim(std::string_view s) {
    while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.remove_prefix(1);
    while (!s.empty() && (s.back() == ' ' || s.back() == '\t' || s.back() == '\r')) s.remove_suffix(1);
    return s;
}

std::string accept_key(std::string_view key) {
    std::string in = std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11";
    unsigned char digest[SHA_DIGEST_LENGTH];
    SHA1(reinterpret_cast<const unsigned char*>(in.data()), in.size(), digest);
    unsigned char out[64];
    int n = EVP_EncodeBlock(out, digest, SHA_DIGEST_LENGTH);
    return {reinterpret_cast<char*>(out), size_t(n)};
}

// WebSocket frame header (server → client: never masked).
void frame_header(std::vector<uint8_t>& out, uint8_t opcode, size_t len) {
    out.push_back(0x80 | opcode);
    if (len < 126) {
        out.push_back(uint8_t(len));
    } else if (len <= 0xFFFF) {
        out.insert(out.end(), {126, uint8_t(len >> 8), uint8_t(len)});
    } else {
        out.push_back(127);
        for (int i = 7; i >= 0; i--) out.push_back(uint8_t(uint64_t(len) >> (8 * i)));
    }
}

class WsSession final : public Session {
public:
    WsSession(std::unique_ptr<tls::TlsStream> stream, SockAddr addr)
        : stream_(std::move(stream)), frames_(QUEUE), controls_(std::make_shared<Channel<proto::ControlMsg>>()) {
        remote_ = addr;
        wake_ = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
        if (wake_ < 0) fail_errno("eventfd");
        thread_ = std::thread([this] { run(); });
    }

    ~WsSession() override {
        frames_.close();
        poke();
        thread_.join();
        close(wake_);
    }

    const char* kind() const override { return "WebSocket"; }
    Controls controls() override { return controls_; }

    void send_frame(const proto::FrameHeader& header, const Bytes& payload, Clock::duration hold) override {
        auto h = header.encode();
        // One message = header + payload (copies the compressed frame once).
        std::vector<uint8_t> msg;
        msg.reserve(14 + h.size() + payload->size());
        frame_header(msg, 0x2, h.size() + payload->size());
        msg.insert(msg.end(), h.begin(), h.end());
        msg.insert(msg.end(), payload->begin(), payload->end());
        if (dead_) fail("WebSocket closed");
        switch (frames_.push_for({hold, std::move(msg)}, STALLED)) {
            case PushResult::Ok: poke(); return;
            case PushResult::Closed: fail("WebSocket closed");
            case PushResult::Timeout:
                fail(std::format("client read nothing for {}s (seq {}, {} frames queued)",
                                 std::chrono::duration_cast<std::chrono::seconds>(STALLED).count(), header.seq, QUEUE));
        }
    }

private:
    struct Out {
        Clock::duration hold;
        std::vector<uint8_t> msg;
    };

    void poke() {
        uint64_t one = 1;
        (void)!write(wake_, &one, sizeof one);
    }

    // The I/O loop: until the client closes, an error, or the session is dropped.
    void run() {
        try {
            loop();
        } catch (const std::exception& e) {
            log::debug(TARGET, "WebSocket failed: {} remote={}", e.what(), remote_.to_string());
        }
        dead_ = true;
        frames_.close();  // makes the next send_frame fail
        controls_->close();
    }

    void loop() {
        int fd = stream_->fd();
        SSL* ssl = stream_->ssl();
        std::vector<uint8_t> out;  // bytes being written
        size_t out_off = 0;
        std::optional<Out> held;  // a frame waiting out its `hold`
        Clock::time_point held_until{};
        bool closing = false;  // close frame queued: end once it's out
        bool want_write_for_read = false, want_read_for_write = false;
        std::vector<uint8_t> in;
        uint8_t buf[16384];

        for (;;) {
            // Refill the output buffer: control replies first, then queued frames.
            if (out_off == out.size()) {
                out.clear();
                out_off = 0;
                if (!replies_.empty()) {
                    out = std::move(replies_.front());
                    replies_.pop_front();
                } else if (closing) {
                    return;
                } else {
                    if (!held) {
                        if (auto f = frames_.try_pop()) {
                            held = std::move(*f);
                            held_until = Clock::now() + held->hold;
                        } else if (frames_.finished()) {
                            // The session was dropped: say goodbye (best effort) and stop.
                            frame_header(out, 0x8, 0);
                            closing = true;
                        }
                    }
                    if (held && Clock::now() >= held_until) {
                        out = std::move(held->msg);
                        held.reset();
                    }
                }
            }

            // Write as much as the socket takes.
            while (out_off < out.size()) {
                ERR_clear_error();
                int n = SSL_write(ssl, out.data() + out_off, int(out.size() - out_off));
                if (n > 0) {
                    out_off += size_t(n);
                    continue;
                }
                int e = SSL_get_error(ssl, n);
                if (e == SSL_ERROR_WANT_WRITE) break;
                if (e == SSL_ERROR_WANT_READ) {
                    want_read_for_write = true;
                    break;
                }
                fail(e == SSL_ERROR_SYSCALL ? std::format("write: {}", std::strerror(errno)) : "write: " + tls::errors());
            }
            if (out_off == out.size() && !out.empty()) continue;  // refill right away

            // Read what's there.
            for (;;) {
                ERR_clear_error();
                int n = SSL_read(ssl, buf, sizeof buf);
                if (n > 0) {
                    in.insert(in.end(), buf, buf + n);
                    if (!parse(in)) {
                        closing = true;  // the client closed; our close reply is queued
                        break;
                    }
                    continue;
                }
                int e = SSL_get_error(ssl, n);
                if (e == SSL_ERROR_WANT_READ) break;
                if (e == SSL_ERROR_WANT_WRITE) {
                    want_write_for_read = true;
                    break;
                }
                if (e == SSL_ERROR_ZERO_RETURN || (e == SSL_ERROR_SYSCALL && errno == 0)) fail("closed by the client");
                fail(e == SSL_ERROR_SYSCALL ? std::format("read: {}", std::strerror(errno)) : "read: " + tls::errors());
            }
            if (!replies_.empty() && out_off == out.size()) continue;

            pollfd p[2] = {{fd, POLLIN, 0}, {wake_, POLLIN, 0}};
            if (out_off < out.size() || want_write_for_read) p[0].events |= POLLOUT;
            int timeout = -1;
            if (held) {
                auto left = std::chrono::ceil<std::chrono::milliseconds>(held_until - Clock::now()).count();
                timeout = int(std::max<int64_t>(left, 0));
            }
            if (poll(p, 2, timeout) < 0 && errno != EINTR) fail_errno("poll");
            if (p[1].revents & POLLIN) {
                uint64_t v;
                (void)!read(wake_, &v, sizeof v);
            }
            want_write_for_read = want_read_for_write = false;
        }
    }

    // Takes complete frames out of `in`. False once the client sent a close frame.
    bool parse(std::vector<uint8_t>& in) {
        size_t pos = 0;
        bool open = true;
        while (open) {
            size_t avail = in.size() - pos;
            if (avail < 2) break;
            const uint8_t* p = in.data() + pos;
            bool fin = p[0] & 0x80;
            uint8_t opcode = p[0] & 0x0F;
            bool masked = p[1] & 0x80;
            uint64_t len = p[1] & 0x7F;
            size_t hdr = 2;
            if (len == 126) {
                if (avail < 4) break;
                len = uint64_t(p[2]) << 8 | p[3];
                hdr = 4;
            } else if (len == 127) {
                if (avail < 10) break;
                len = 0;
                for (int i = 0; i < 8; i++) len = len << 8 | p[2 + i];
                hdr = 10;
            }
            if (!masked) fail("client frame not masked");
            if (len > MAX_MESSAGE) fail(std::format("client message of {} bytes", len));
            if (avail < hdr + 4 + len) break;
            const uint8_t* mask = p + hdr;
            std::vector<uint8_t> data(p + hdr + 4, p + hdr + 4 + len);
            for (size_t i = 0; i < data.size(); i++) data[i] ^= mask[i % 4];
            pos += hdr + 4 + len;

            switch (opcode) {
                case 0x0:  // continuation
                case 0x1:
                case 0x2:
                    message_.insert(message_.end(), data.begin(), data.end());
                    if (message_.size() > MAX_MESSAGE) fail("client message too large");
                    if (fin) {
                        if (opcode != 0x1 && !(opcode == 0 && text_)) on_binary(message_);
                        message_.clear();
                        text_ = false;
                    } else if (opcode == 0x1) {
                        text_ = true;
                    }
                    break;
                case 0x8: {  // close: echo the status code, then end
                    std::vector<uint8_t> r;
                    size_t n = std::min<size_t>(data.size(), 2);
                    frame_header(r, 0x8, n);
                    r.insert(r.end(), data.begin(), data.begin() + ptrdiff_t(n));
                    replies_.push_back(std::move(r));
                    open = false;
                    break;
                }
                case 0x9: {  // ping → pong
                    std::vector<uint8_t> r;
                    frame_header(r, 0xA, data.size());
                    r.insert(r.end(), data.begin(), data.end());
                    replies_.push_back(std::move(r));
                    break;
                }
                default: break;  // pong, reserved
            }
        }
        in.erase(in.begin(), in.begin() + ptrdiff_t(pos));
        return open;
    }

    void on_binary(const std::vector<uint8_t>& data) {
        if (controls_->closed()) return;
        try {
            control_.feed(data, [&](const proto::ControlMsg& m) { controls_->push(m); });
        } catch (const std::exception& e) {
            log::debug(TARGET, "control: {} remote={}", e.what(), remote_.to_string());
            controls_->close();
        }
    }

    std::unique_ptr<tls::TlsStream> stream_;
    Channel<Out> frames_;
    Controls controls_;
    proto::ControlReader control_;
    std::deque<std::vector<uint8_t>> replies_;  // pongs and the close reply (I/O thread only)
    std::vector<uint8_t> message_;              // a fragmented message being put together
    bool text_ = false;
    std::atomic<bool> dead_{false};
    int wake_ = -1;
    std::thread thread_;
};

class WsPending final : public Pending {
public:
    WsPending(int fd, SockAddr addr, tls::Ctx ctx) : fd_(fd), addr_(addr), ctx_(std::move(ctx)) {}
    ~WsPending() override {
        if (fd_ >= 0) close(fd_);
    }

    // TLS and WebSocket handshakes, then the I/O thread takes over.
    std::unique_ptr<Session> establish() override {
        int one = 1;
        setsockopt(fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(HANDSHAKE_TIMEOUT);
        tls::set_timeouts(fd_, ms, ms);
        auto stream = std::make_unique<tls::TlsStream>(ctx_, std::exchange(fd_, -1));
        with_context("TLS handshake", [&] { stream->accept(); });
        with_context("WebSocket handshake", [&] { upgrade(*stream); });
        int fd = stream->fd();
        tls::set_timeouts(fd, {}, {});
        fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
        log::info(TARGET, "client connected (WebSocket) remote={}", addr_.to_string());
        return std::make_unique<WsSession>(std::move(stream), addr_);
    }

private:
    static void upgrade(tls::TlsStream& s) {
        std::string head;
        uint8_t buf[1024];
        while (head.find("\r\n\r\n") == std::string::npos) {
            size_t n = s.read(buf);
            if (n == 0) fail("connection closed");
            head.append(reinterpret_cast<char*>(buf), n);
            if (head.size() > 16 * 1024) fail("request head too large");
        }
        std::string key, upgrade_hdr, version;
        size_t pos = head.find("\r\n");
        std::string_view request_line(head.data(), pos);
        while (pos != std::string::npos) {
            size_t next = head.find("\r\n", pos + 2);
            if (next == std::string::npos || next == pos + 2) break;
            std::string_view line(head.data() + pos + 2, next - pos - 2);
            pos = next;
            auto colon = line.find(':');
            if (colon == std::string_view::npos) continue;
            auto name = lower(line.substr(0, colon));
            auto value = trim(line.substr(colon + 1));
            if (name == "sec-websocket-key") key = value;
            else if (name == "upgrade") upgrade_hdr = lower(value);
            else if (name == "sec-websocket-version") version = value;
        }
        if (!request_line.starts_with("GET ") || upgrade_hdr != "websocket" || key.empty() || version != "13") {
            s.write_all("HTTP/1.1 400 Bad Request\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");
            fail("not a WebSocket upgrade: " + std::string(request_line));
        }
        s.write_all(std::format("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n"
                                "Sec-WebSocket-Accept: {}\r\n\r\n",
                                accept_key(key)));
    }

    int fd_;
    SockAddr addr_;
    tls::Ctx ctx_;
};

}  // namespace

WsListener::WsListener(uint16_t port, const std::filesystem::path& cert, const std::filesystem::path& key,
                       std::shared_ptr<Channel<std::unique_ptr<Pending>>> out)
    : ctx_(tls::server_ctx(cert, key)), out_(std::move(out)) {
    fd_ = tcp_listen(port, "WebSocket");
    stop_ = eventfd(0, EFD_CLOEXEC);
    log::info(TARGET, "WebSocket listening on tcp/{}", port);
    thread_ = std::thread([this] { run(); });
}

WsListener::~WsListener() {
    uint64_t one = 1;
    (void)!write(stop_, &one, sizeof one);
    thread_.join();
    close(fd_);
    close(stop_);
}

void WsListener::run() {
    for (;;) {
        pollfd p[2] = {{fd_, POLLIN, 0}, {stop_, POLLIN, 0}};
        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR) continue;
            log::warn(TARGET, "poll: {}", std::strerror(errno));
            return;
        }
        if (p[1].revents) return;
        SockAddr addr;
        addr.len = sizeof addr.ss;
        int fd = accept4(fd_, addr.sa(), &addr.len, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno != EINTR && errno != EAGAIN) log::warn(TARGET, "tcp accept: {}", std::strerror(errno));
            continue;
        }
        out_->push(std::make_unique<WsPending>(fd, addr, ctx_));
    }
}

}  // namespace ld::transport
