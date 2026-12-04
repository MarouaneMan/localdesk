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

#include <fcntl.h>
#include <netinet/tcp.h>
#include <openssl/err.h>
#include <openssl/evp.h>
#include <openssl/sha.h>
#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstring>
#include <deque>
#include <format>
#include <mutex>
#include <utility>

#include "common/log.h"
#include "transport/http.h"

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
// TLS record size: a frame's first record carries its headers and the start of its payload in
// one buffer, the rest is written from the shared payload without a copy.
constexpr size_t RECORD = 16384;
// The socket counts as writable only when less than this is still unsent in the kernel
// (TCP_NOTSENT_LOWAT), so "sent" means on its way, not parked in a large socket buffer.
constexpr int NOTSENT_LOWAT = 16384;
// Pongs and close replies waiting to be written. A client that pings faster than it reads
// would otherwise grow this without bound.
constexpr size_t MAX_REPLIES = 16;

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
        thread_ = std::thread([this] { run(); });
    }

    ~WsSession() override {
        frames_.close();
        wake_.notify();
        thread_.join();
    }

    const char* kind() const override { return "WebSocket"; }
    bool busy() const override { return !dead_ && pending_ > 0; }
    void set_ready_wakeup(std::shared_ptr<Wakeup> w) override {
        std::lock_guard lock(ready_m_);
        ready_wake_ = std::move(w);
    }
    Controls controls() override { return controls_; }

    void send_frame(const proto::FrameHeader& header, const Bytes& payload, Clock::duration hold) override {
        // One binary message: WebSocket header, frame header, payload.
        auto h = header.encode();
        Out o{.hold = hold, .frame = true, .body = payload};
        o.head.reserve(RECORD);
        frame_header(o.head, 0x2, h.size() + payload->size());
        o.head.insert(o.head.end(), h.begin(), h.end());
        o.body_off = std::min(payload->size(), RECORD - o.head.size());
        o.head.insert(o.head.end(), payload->begin(), payload->begin() + ptrdiff_t(o.body_off));
        if (dead_) fail("WebSocket closed");
        pending_++;
        switch (frames_.push_for(std::move(o), STALLED)) {
            case PushResult::Ok: wake_.notify(); return;
            case PushResult::Closed: fail("WebSocket closed");
            case PushResult::Timeout:
                fail(std::format("client read nothing for {}s (seq {}, {} frames queued)",
                                 std::chrono::duration_cast<std::chrono::seconds>(STALLED).count(), header.seq, QUEUE));
        }
    }

private:
    // Bytes to write: `head`, then body[body_off..].
    struct Out {
        Clock::duration hold{};
        bool frame = false;  // a video frame (counted in pending_), not a pong or close
        std::vector<uint8_t> head;
        Bytes body;
        size_t body_off = 0;
        size_t head_off = 0;  // written so far

        // The next bytes to write; empty once all is written.
        std::span<const uint8_t> next() const {
            if (head_off < head.size()) return std::span(head).subspan(head_off);
            if (body && body_off < body->size()) return std::span(*body).subspan(body_off);
            return {};
        }
        void advance(size_t n) {
            if (head_off < head.size()) head_off += n;
            else body_off += n;
        }
    };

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
        ready();
    }

    void loop() {
        int fd = stream_->fd();
        SSL* ssl = stream_->ssl();
        std::optional<Out> out;  // being written
        std::optional<Out> held;  // a frame waiting out its `hold`
        Clock::time_point held_until{};
        bool closing = false;  // close frame queued: end once it's out
        bool want_write_for_read = false;  // SSL_read needs the socket writable
        int undrained = 0;  // frames fully written, waiting for the kernel's unsent bytes to drop
        std::vector<uint8_t> in;
        uint8_t buf[16384];

        for (;;) {
            // Refill: control replies first, then queued frames.
            if (!out) {
                if (!replies_.empty()) {
                    out = Out{.head = std::move(replies_.front())};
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
                            out.emplace();
                            frame_header(out->head, 0x8, 0);
                            closing = true;
                        }
                    }
                    if (held && Clock::now() >= held_until) {
                        out = std::move(held);
                        held.reset();
                    }
                }
            }

            // Write as much as the socket takes.
            // A retry after WANT_WRITE passes the same bytes again, as OpenSSL requires.
            bool written = false;  // an Out finished: refill before reading
            while (out) {
                auto next = out->next();
                if (next.empty()) {
                    if (out->frame) undrained++;
                    out.reset();
                    written = true;
                    break;
                }
                ERR_clear_error();
                int n = SSL_write(ssl, next.data(), int(next.size()));
                if (n > 0) {
                    out->advance(size_t(n));
                    continue;
                }
                int e = SSL_get_error(ssl, n);
                if (e == SSL_ERROR_WANT_WRITE || e == SSL_ERROR_WANT_READ) break;  // we always poll for reading
                fail(e == SSL_ERROR_SYSCALL ? std::format("write: {}", std::strerror(errno)) : "write: " + tls::errors());
            }
            if (written) continue;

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
            if (!replies_.empty() && !out) continue;

            pollfd p[2] = {{fd, POLLIN, 0}, {wake_.get(), POLLIN, 0}};
            if (out || want_write_for_read || undrained) p[0].events |= POLLOUT;
            int timeout = -1;
            if (held) {
                auto left = std::chrono::ceil<std::chrono::milliseconds>(held_until - Clock::now()).count();
                timeout = int(std::max<int64_t>(left, 0));
            }
            if (poll(p, 2, timeout) < 0 && errno != EINTR) fail_errno("poll");
            if (p[1].revents & POLLIN) wake_.clear();
            want_write_for_read = false;
            // Writable with nothing left to write: the kernel's unsent backlog is under
            // NOTSENT_LOWAT, so those frames are on their way.
            if (undrained && !out && (p[0].revents & POLLOUT)) {
                pending_ -= std::exchange(undrained, 0);
                ready();
            }
        }
    }

    void ready() {
        std::lock_guard lock(ready_m_);
        if (ready_wake_) ready_wake_->notify();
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
        if (replies_.size() > MAX_REPLIES) fail("client pings faster than it reads");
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
    std::atomic<int> pending_{0};  // frames queued, being written or not yet drained
    std::mutex ready_m_;
    std::shared_ptr<Wakeup> ready_wake_;
    EventFd wake_;  // send_frame and the destructor wake the I/O thread
    std::thread thread_;
};

class WsPending final : public Pending {
public:
    WsPending(Fd fd, SockAddr addr, tls::Ctx ctx) : fd_(std::move(fd)), addr_(addr), ctx_(std::move(ctx)) {}

    // TLS and WebSocket handshakes, then the I/O thread takes over.
    std::unique_ptr<Session> establish() override {
        int one = 1;
        setsockopt(fd_.get(), IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
        int lowat = NOTSENT_LOWAT;
        setsockopt(fd_.get(), IPPROTO_TCP, TCP_NOTSENT_LOWAT, &lowat, sizeof lowat);
        auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(HANDSHAKE_TIMEOUT);
        tls::set_timeouts(fd_.get(), ms, ms);
        auto stream = std::make_unique<tls::TlsStream>(ctx_, std::move(fd_));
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
        http::Reader r(s);
        auto req = http::read_request(r);
        if (!req) fail("connection closed");
        if (req->method != "GET" || req->upgrade != "websocket" || !req->ws_key || req->ws_version != "13") {
            http::simple(s, "400 Bad Request", "Connection: close\r\n");
            fail(std::format("not a WebSocket upgrade: {} {}", req->method, req->path));
        }
        // The client sends nothing more before our answer, so the Reader holds no extra bytes.
        s.write_all(std::format("HTTP/1.1 101 Switching Protocols\r\nConnection: Upgrade\r\nUpgrade: websocket\r\n"
                                "Sec-WebSocket-Accept: {}\r\n\r\n",
                                accept_key(*req->ws_key)));
    }

    Fd fd_;
    SockAddr addr_;
    tls::Ctx ctx_;
};

}  // namespace

WsListener::WsListener(uint16_t port, const std::filesystem::path& cert, const std::filesystem::path& key,
                       std::shared_ptr<Channel<std::unique_ptr<Pending>>> out)
    : acceptor_(tcp_listen(port, "WebSocket"), "WebSocket",
                [ctx = tls::server_ctx(cert, key), out = std::move(out)](Fd fd, SockAddr addr) {
                    out->push(std::make_unique<WsPending>(std::move(fd), addr, ctx));
                }) {
    log::info(TARGET, "WebSocket listening on tcp/{}", port);
}

}  // namespace ld::transport
