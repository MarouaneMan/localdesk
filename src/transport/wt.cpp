// WebTransport server: QUIC from ngtcp2, TLS from OpenSSL (ngtcp2_crypto_ossl), and just
// enough HTTP/3 for WebTransport, written here (nghttp3 only decodes the request's QPACK).
//
// One thread owns every connection: it polls the UDP socket, an eventfd for commands from the
// session threads, and the connections' timers. Sessions call send_frame from their own
// thread; it posts the frame here and waits until its stream is open (QUIC stream credit may
// make it wait), so frames keep their order.
//
// Frames go out oldest stream first: streams are kept in a map ordered by stream id, which is
// the order they were opened in, and every packet takes data from the first stream that has
// some (and isn't flow-control blocked). A keyframe thus goes out whole before the frames that
// need it.

#include "transport/wt.h"

#include <netinet/in.h>
#include <netinet/udp.h>
#include <ngtcp2/ngtcp2.h>
#include <ngtcp2/ngtcp2_crypto.h>
#include <ngtcp2/ngtcp2_crypto_ossl.h>
#include <nghttp3/nghttp3.h>
#include <openssl/err.h>
#include <openssl/rand.h>
#include <openssl/ssl.h>
#include <poll.h>
#include <unistd.h>

#include <atomic>
#include <cstdarg>
#include <cerrno>
#include <cstring>
#include <format>
#include <functional>
#include <future>
#include <map>
#include <unordered_map>

#include "common/fd.h"
#include "common/log.h"
#include "transport/tls.h"

namespace ld::transport {
namespace {

void ngtcp2_log(void*, const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

constexpr const char* TARGET = "transport";
constexpr auto IDLE_TIMEOUT = std::chrono::seconds(5);
constexpr auto KEEP_ALIVE = std::chrono::seconds(1);
// Opening a stream waits for the client to grant more streams. If that takes longer than
// this, the client is falling behind and we log it.
constexpr auto SLOW_OPEN = std::chrono::milliseconds(100);
constexpr size_t SCID_LEN = 18;
constexpr size_t MAX_PKT = 1500;
// Packets written per connection per round before giving others (and the socket) a turn.
constexpr size_t BURST = 64;
// Bytes per GSO sendmsg (the kernel takes up to 64 KiB).
constexpr size_t GSO_MAX_BYTES = 65'000;
// Largest HTTP/3 frame kept in memory (a request's HEADERS). Larger frames that we ignore anyway
// (DATA on the session stream) are skipped without buffering; a larger HEADERS ends the
// connection.
constexpr uint64_t MAX_FRAME = 64 * 1024;

// HTTP/3 and WebTransport numbers.
constexpr uint64_t H3_STREAM_CONTROL = 0x00;
constexpr uint64_t H3_FRAME_HEADERS = 0x01;
constexpr uint64_t H3_FRAME_SETTINGS = 0x04;
constexpr uint64_t WT_STREAM_UNI = 0x54;
constexpr uint64_t WT_STREAM_BIDI = 0x41;
constexpr uint64_t H3_NO_ERROR = 0x100;
constexpr uint64_t H3_REQUEST_CANCELLED = 0x10c;

ngtcp2_tstamp now_ns() {
    return ngtcp2_tstamp(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now().time_since_epoch()).count());
}

void put_varint(std::vector<uint8_t>& out, uint64_t v) {
    if (v < 64) {
        out.push_back(uint8_t(v));
    } else if (v < 16384) {
        out.insert(out.end(), {uint8_t(0x40 | v >> 8), uint8_t(v)});
    } else if (v < (1u << 30)) {
        out.insert(out.end(), {uint8_t(0x80 | v >> 24), uint8_t(v >> 16), uint8_t(v >> 8), uint8_t(v)});
    } else {
        out.push_back(uint8_t(0xC0 | v >> 56));
        for (int i = 6; i >= 0; i--) out.push_back(uint8_t(v >> (8 * i)));
    }
}

// Reads a varint at `pos`; false if `b` doesn't hold all of it yet.
bool get_varint(const std::vector<uint8_t>& b, size_t& pos, uint64_t& v) {
    if (pos >= b.size()) return false;
    size_t len = size_t(1) << (b[pos] >> 6);
    if (pos + len > b.size()) return false;
    v = b[pos] & 0x3F;
    for (size_t i = 1; i < len; i++) v = v << 8 | b[pos + i];
    pos += len;
    return true;
}

// Our SETTINGS (Chrome accepts these): no QPACK dynamic table, extended CONNECT, HTTP
// datagrams, WebTransport (draft-02's ENABLE_WEBTRANSPORT and the later MAX_SESSIONS).
std::vector<uint8_t> control_stream() {
    std::vector<uint8_t> settings;
    for (auto [id, value] : std::initializer_list<std::pair<uint64_t, uint64_t>>{
             {0x01, 0}, {0x07, 0}, {0x08, 1}, {0x2b603742, 1}, {0x33, 1}, {0xc671706a, 1}}) {
        put_varint(settings, id);
        put_varint(settings, value);
    }
    std::vector<uint8_t> out;
    put_varint(out, H3_STREAM_CONTROL);
    put_varint(out, H3_FRAME_SETTINGS);
    put_varint(out, settings.size());
    out.insert(out.end(), settings.begin(), settings.end());
    return out;
}

// A HEADERS frame holding only :status, from QPACK's static table (no dynamic table, no
// Huffman): 200 is index 25, 404 index 27.
std::vector<uint8_t> status_headers(int status) {
    uint8_t index = status == 200 ? 25 : 27;
    return {uint8_t(H3_FRAME_HEADERS), 3, 0x00, 0x00, uint8_t(0xC0 | index)};
}

std::string cid_key(const uint8_t* data, size_t len) { return {reinterpret_cast<const char*>(data), len}; }

struct SessionShared;

// A frame waiting for its stream to open, and the session thread waiting for that.
struct OpenRequest {
    std::vector<uint8_t> head;  // stream type, session id, frame header
    Bytes payload;
    Clock::duration hold{};
    uint32_t seq = 0;
    std::promise<std::string> opened;  // "" or why it failed
    std::atomic<bool> cancelled{false};
};

struct OutStream {
    std::vector<uint8_t> head;
    Bytes payload;  // may be null
    size_t off = 0;
    bool fin = true;
    bool fin_sent = false;
    Clock::time_point not_before{};
    bool blocked = false;  // flow control, for this write round
    std::shared_ptr<SessionShared> counted;  // counted in its in_flight until fin_sent
    bool closed = false;  // stream_close came; erased before the next write round

    size_t size() const { return head.size() + (payload ? payload->size() : 0); }
};

enum class InKind { Unknown, Ignore, Request, Control };

struct InStream {
    InKind kind = InKind::Unknown;
    std::vector<uint8_t> buf;
    uint64_t skip = 0;  // bytes of an ignored frame still to drop
    nghttp3_qpack_stream_context* qpack = nullptr;
    bool answered = false;
};

struct SessionShared {
    uint64_t conn_id = 0;
    std::weak_ptr<WtServer::Core> core;
    Controls controls = std::make_shared<Channel<proto::ControlMsg>>();
    std::atomic<bool> gone{false};
    std::atomic<int> in_flight{0};
    std::atomic<uint64_t> rtt_us{0};
    uint64_t session_id = 0;  // the CONNECT stream
};

}  // namespace

struct WtServer::Core : std::enable_shared_from_this<WtServer::Core> {
    struct Conn {
        Core* core = nullptr;
        uint64_t id = 0;
        ngtcp2_conn* conn = nullptr;
        SSL* ssl = nullptr;
        ngtcp2_crypto_ossl_ctx* octx = nullptr;
        ngtcp2_crypto_conn_ref ref{};
        ngtcp2_path_storage ps{};
        SockAddr remote, local;
        std::vector<std::string> cids;
        std::map<int64_t, OutStream> out;
        std::map<int64_t, InStream> in;
        std::deque<std::shared_ptr<OpenRequest>> waiting;  // for stream credit
        std::shared_ptr<SessionShared> session;
        int64_t session_stream = -1;
        int64_t control_stream = -1;  // the client's bidi control stream
        nghttp3_qpack_decoder* qpack = nullptr;
        proto::ControlReader control_reader;
        bool dead = false;
    };

    Fd fd;
    EventFd wake;
    uint16_t port = 0;
    SSL_CTX* ssl_ctx = nullptr;
    std::shared_ptr<Channel<std::unique_ptr<Pending>>> out;
    std::thread thread;
    std::atomic<bool> stopping{false};

    std::mutex cmd_mutex;
    std::vector<std::function<void()>> cmds;

    // QUIC thread only.
    std::unordered_map<std::string, Conn*> by_cid;
    std::map<uint64_t, std::unique_ptr<Conn>> conns;
    uint64_t next_conn_id = 1;
    uint8_t reset_secret[32]{};
    ngtcp2_callbacks callbacks{};

    ~Core() {
        if (ssl_ctx) SSL_CTX_free(ssl_ctx);
    }

    // Runs `f` on the QUIC thread. Dropped once the server stopped.
    void post(std::function<void()> f) {
        if (stopping) return;
        {
            std::lock_guard lock(cmd_mutex);
            cmds.push_back(std::move(f));
        }
        wake.notify();
    }

    void run();
    void on_packet(const uint8_t* data, size_t len, const SockAddr& remote, const SockAddr& local);
    Conn* accept_conn(const uint8_t* data, size_t len, const SockAddr& remote, const SockAddr& local);
    void write_conn(Conn& c);
    void send_packet(Conn& c, const uint8_t* data, size_t len, size_t segment = 0);
    // UDP GSO: one sendmsg for a run of packets. Turned off if the kernel refuses it.
    bool gso = true;
    void close_conn(Conn& c, uint64_t app_error, const char* why);
    void destroy(Conn& c);
    void open_waiting(Conn& c);
    void open_frame(Conn& c, const std::shared_ptr<OpenRequest>& r);
    void on_stream_data(Conn& c, int64_t id, const uint8_t* data, size_t len, bool fin);
    void on_request(Conn& c, int64_t id, InStream& s, const uint8_t* data, size_t len);
    void register_cid(Conn& c, const uint8_t* data, size_t len);
};

namespace {

using Conn = WtServer::Core::Conn;

Conn* conn_of(void* user_data) { return static_cast<Conn*>(user_data); }

ngtcp2_conn* get_conn(ngtcp2_crypto_conn_ref* ref) { return static_cast<Conn*>(ref->user_data)->conn; }

void rand_cb(uint8_t* dest, size_t len, const ngtcp2_rand_ctx*) { RAND_bytes(dest, int(len)); }

int get_new_cid_cb(ngtcp2_conn*, ngtcp2_cid* cid, uint8_t* token, size_t cidlen, void* user_data) {
    auto* c = conn_of(user_data);
    if (RAND_bytes(cid->data, int(cidlen)) != 1) return NGTCP2_ERR_CALLBACK_FAILURE;
    cid->datalen = cidlen;
    if (ngtcp2_crypto_generate_stateless_reset_token(token, c->core->reset_secret, sizeof c->core->reset_secret, cid) != 0) {
        return NGTCP2_ERR_CALLBACK_FAILURE;
    }
    c->core->register_cid(*c, cid->data, cid->datalen);
    return 0;
}

int remove_cid_cb(ngtcp2_conn*, const ngtcp2_cid* cid, void* user_data) {
    auto* c = conn_of(user_data);
    auto key = cid_key(cid->data, cid->datalen);
    c->core->by_cid.erase(key);
    std::erase(c->cids, key);
    return 0;
}

int handshake_completed_cb(ngtcp2_conn* conn, void* user_data) {
    auto* c = conn_of(user_data);
    int64_t id;
    if (ngtcp2_conn_open_uni_stream(conn, &id, nullptr) != 0) return NGTCP2_ERR_CALLBACK_FAILURE;
    c->out[id] = OutStream{.head = control_stream(), .fin = false};
    return 0;
}

int recv_stream_data_cb(ngtcp2_conn* conn, uint32_t flags, int64_t id, uint64_t, const uint8_t* data, size_t len,
                        void* user_data, void*) {
    auto* c = conn_of(user_data);
    // Everything is consumed right away (it's small: requests, settings, control messages).
    ngtcp2_conn_extend_max_stream_offset(conn, id, len);
    ngtcp2_conn_extend_max_offset(conn, len);
    c->core->on_stream_data(*c, id, data, len, flags & NGTCP2_STREAM_DATA_FLAG_FIN);
    return 0;
}

int stream_close_cb(ngtcp2_conn*, uint32_t, int64_t id, uint64_t, void* user_data, void*) {
    auto* c = conn_of(user_data);
    if (auto it = c->out.find(id); it != c->out.end()) {
        // Erased later: a write round may be looking at it.
        if (it->second.counted) std::exchange(it->second.counted, nullptr)->in_flight--;
        it->second.closed = true;
    }
    if (auto it = c->in.find(id); it != c->in.end()) {
        if (it->second.qpack) nghttp3_qpack_stream_context_del(it->second.qpack);
        c->in.erase(it);
    }
    // Client-initiated bidi streams also reach here on our side's close.
    if (id == c->control_stream && c->session) {
        log::debug(TARGET, "control stream ended remote={}", c->remote.to_string());
        c->session->controls->close();
    }
    if (id == c->session_stream) c->dead = true;  // the session ended; close the connection
    return 0;
}

int stream_reset_cb(ngtcp2_conn*, int64_t id, uint64_t, uint64_t, void* user_data, void*) {
    auto* c = conn_of(user_data);
    if (id == c->control_stream && c->session) c->session->controls->close();
    if (id == c->session_stream) c->dead = true;
    return 0;
}

int extend_max_local_streams_uni_cb(ngtcp2_conn*, uint64_t, void* user_data) {
    auto* c = conn_of(user_data);
    c->core->open_waiting(*c);
    return 0;
}

int extend_max_stream_data_cb(ngtcp2_conn*, int64_t id, uint64_t, void* user_data, void*) {
    auto* c = conn_of(user_data);
    if (auto it = c->out.find(id); it != c->out.end()) it->second.blocked = false;
    return 0;
}

// A WebTransport session as seen by the session thread.
class WtSession final : public Session {
public:
    explicit WtSession(std::shared_ptr<SessionShared> s, SockAddr remote) : s_(std::move(s)) { remote_ = remote; }

    ~WtSession() override {
        // Dropping the session closes the connection.
        if (auto core = s_->core.lock()) {
            auto id = s_->conn_id;
            core->post([core = core.get(), id] {
                if (auto it = core->conns.find(id); it != core->conns.end()) core->close_conn(*it->second, H3_NO_ERROR, "session ended");
            });
        }
        s_->controls->close();
    }

    const char* kind() const override { return "WebTransport"; }
    Controls controls() override { return s_->controls; }

    void send_frame(const proto::FrameHeader& header, const Bytes& payload, Clock::duration hold) override {
        auto core = s_->core.lock();
        if (!core || s_->gone) fail("connection closed");
        auto r = std::make_shared<OpenRequest>();
        put_varint(r->head, WT_STREAM_UNI);
        put_varint(r->head, s_->session_id);
        auto h = header.encode();
        r->head.insert(r->head.end(), h.begin(), h.end());
        r->payload = payload;
        r->hold = hold;
        r->seq = header.seq;
        auto opened = r->opened.get_future();
        auto start = Clock::now();
        auto id = s_->conn_id;
        core->post([core = core.get(), id, r] {
            auto it = core->conns.find(id);
            if (it == core->conns.end()) {
                r->opened.set_value("connection closed");
                return;
            }
            core->open_frame(*it->second, r);
        });
        core.reset();
        if (opened.wait_for(STALLED) != std::future_status::ready) {
            r->cancelled = true;
            fail(std::format("client accepted no new stream for {}s (seq {}, {} frame streams still being written, rtt {:.3} ms)",
                             std::chrono::duration_cast<std::chrono::seconds>(STALLED).count(), header.seq,
                             s_->in_flight.load(), double(s_->rtt_us.load()) / 1000.0));
        }
        if (auto err = opened.get(); !err.empty()) fail(err);
        auto waited = Clock::now() - start;
        if (waited > SLOW_OPEN) {
            log::warn(TARGET, "waited {:.1f} ms for the client to accept a new stream seq={} remote={}",
                      std::chrono::duration<double, std::milli>(waited).count(), header.seq, remote_.to_string());
        }
    }

private:
    std::shared_ptr<SessionShared> s_;
};

class WtPending final : public Pending {
public:
    explicit WtPending(std::unique_ptr<Session> s) : s_(std::move(s)) {}
    std::unique_ptr<Session> establish() override { return std::move(s_); }

private:
    std::unique_ptr<Session> s_;
};

}  // namespace

void WtServer::Core::register_cid(Conn& c, const uint8_t* data, size_t len) {
    auto key = cid_key(data, len);
    by_cid[key] = &c;
    c.cids.push_back(std::move(key));
}

void WtServer::Core::run() {
    std::vector<uint8_t> buf(65536);
    for (;;) {
        // The nearest timer: a connection's expiry or a held frame.
        ngtcp2_tstamp now = now_ns();
        ngtcp2_tstamp next = UINT64_MAX;
        auto now_tp = Clock::now();
        for (auto& [_, c] : conns) {
            next = std::min(next, ngtcp2_conn_get_expiry(c->conn));
            for (auto& [__, s] : c->out) {
                if (s.not_before > now_tp && s.off < s.size()) {
                    auto ns = std::chrono::duration_cast<std::chrono::nanoseconds>(s.not_before - now_tp).count();
                    next = std::min(next, now + ngtcp2_tstamp(ns));
                }
            }
        }
        int timeout = -1;
        if (next != UINT64_MAX) timeout = next <= now ? 0 : int((next - now + 999'999) / 1'000'000);

        pollfd p[2] = {{fd.get(), POLLIN, 0}, {wake.get(), POLLIN, 0}};
        if (poll(p, 2, timeout) < 0 && errno != EINTR) {
            log::error(TARGET, "WebTransport poll: {}", std::strerror(errno));
            break;
        }
        if (p[1].revents & POLLIN) {
            wake.clear();
            std::vector<std::function<void()>> todo;
            {
                std::lock_guard lock(cmd_mutex);
                todo.swap(cmds);
            }
            for (auto& f : todo) f();
            if (stopping) break;
        }
        if (p[0].revents & POLLIN) {
            // Drain the socket.
            for (int i = 0; i < 256; i++) {
                SockAddr remote;
                iovec iov{buf.data(), buf.size()};
                alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(in6_pktinfo))];
                msghdr msg{};
                msg.msg_name = &remote.ss;
                msg.msg_namelen = sizeof remote.ss;
                msg.msg_iov = &iov;
                msg.msg_iovlen = 1;
                msg.msg_control = ctrl;
                msg.msg_controllen = sizeof ctrl;
                ssize_t n = recvmsg(fd.get(), &msg, MSG_DONTWAIT);
                if (n < 0) break;
                remote.len = msg.msg_namelen;
                SockAddr local;
                auto* l6 = reinterpret_cast<sockaddr_in6*>(&local.ss);
                l6->sin6_family = AF_INET6;
                l6->sin6_port = htons(port);
                local.len = sizeof(sockaddr_in6);
                for (cmsghdr* cm = CMSG_FIRSTHDR(&msg); cm; cm = CMSG_NXTHDR(&msg, cm)) {
                    if (cm->cmsg_level == IPPROTO_IPV6 && cm->cmsg_type == IPV6_PKTINFO) {
                        in6_pktinfo pi;
                        std::memcpy(&pi, CMSG_DATA(cm), sizeof pi);
                        l6->sin6_addr = pi.ipi6_addr;
                    }
                }
                on_packet(buf.data(), size_t(n), remote, local);
            }
        }
        // Timers, then writes, for every connection.
        now = now_ns();
        for (auto& [_, c] : conns) {
            if (c->dead) continue;
            if (ngtcp2_conn_get_expiry(c->conn) <= now) {
                int rv = ngtcp2_conn_handle_expiry(c->conn, now);
                if (rv == NGTCP2_ERR_IDLE_CLOSE) {
                    log::debug(TARGET, "idle timeout remote={}", c->remote.to_string());
                    destroy(*c);
                    continue;
                }
                if (rv != 0) {
                    close_conn(*c, 0, ngtcp2_strerror(rv));
                    continue;
                }
            }
            write_conn(*c);
        }
        for (auto it = conns.begin(); it != conns.end();) {
            if (it->second->dead) {
                if (it->second->conn) close_conn(*it->second, H3_NO_ERROR, "session closed");
                it = conns.erase(it);
            } else {
                ++it;
            }
        }
    }
    // Shutting down (or poll failed): close everything; later posts are dropped.
    stopping = true;
    for (auto& [_, c] : conns) {
        if (c->conn) close_conn(*c, H3_NO_ERROR, "server shutting down");
    }
    conns.clear();
}

void WtServer::Core::on_packet(const uint8_t* data, size_t len, const SockAddr& remote, const SockAddr& local) {
    ngtcp2_version_cid vc;
    int rv = ngtcp2_pkt_decode_version_cid(&vc, data, len, SCID_LEN);
    if (rv == NGTCP2_ERR_VERSION_NEGOTIATION) {
        uint8_t out[256];
        uint8_t unused;
        RAND_bytes(&unused, 1);
        uint32_t versions[] = {NGTCP2_PROTO_VER_V1};
        auto n = ngtcp2_pkt_write_version_negotiation(out, sizeof out, unused, vc.scid, vc.scidlen, vc.dcid, vc.dcidlen,
                                                      versions, 1);
        if (n > 0) sendto(fd.get(), out, size_t(n), 0, remote.sa(), remote.len);
        return;
    }
    if (rv != 0) return;
    Conn* c = nullptr;
    if (auto it = by_cid.find(cid_key(vc.dcid, vc.dcidlen)); it != by_cid.end()) c = it->second;
    if (!c) {
        c = accept_conn(data, len, remote, local);
        if (!c) return;
    }
    if (c->dead) return;
    ngtcp2_path path{{const_cast<sockaddr*>(local.sa()), local.len}, {const_cast<sockaddr*>(remote.sa()), remote.len}, nullptr};
    ngtcp2_pkt_info pi{};
    rv = ngtcp2_conn_read_pkt(c->conn, &path, &pi, data, len, now_ns());
    if (rv != 0) {
        if (rv == NGTCP2_ERR_DRAINING || rv == NGTCP2_ERR_DROP_CONN) {
            const ngtcp2_ccerr* e = ngtcp2_conn_get_ccerr(c->conn);
            // A client that rejects our certificate closes during the handshake with a TLS
            // alert (CRYPTO_ERROR = 0x100 + alert; 46 = certificate unknown).
            if (!ngtcp2_conn_get_handshake_completed(c->conn) && e->type == NGTCP2_CCERR_TYPE_TRANSPORT &&
                e->error_code >= 0x100 && e->error_code <= 0x1ff) {
                log::info(TARGET, "TLS handshake failed (alert {}) remote={}: does the client trust the certificate?",
                          e->error_code - 0x100, c->remote.to_string());
            } else {
                log::debug(TARGET, "connection closed by the client remote={}", c->remote.to_string());
            }
            destroy(*c);
        } else if (rv == NGTCP2_ERR_CRYPTO) {
            log::info(TARGET, "TLS handshake failed (alert {}) remote={}: does the client trust the certificate?",
                      ngtcp2_conn_get_tls_alert(c->conn), c->remote.to_string());
            close_conn(*c, 0, "TLS");
        } else {
            log::debug(TARGET, "read_pkt: {} remote={}", ngtcp2_strerror(rv), c->remote.to_string());
            close_conn(*c, 0, ngtcp2_strerror(rv));
        }
        return;
    }
    if (c->session) {
        ngtcp2_conn_info info;
        ngtcp2_conn_get_conn_info(c->conn, &info);
        c->session->rtt_us = info.smoothed_rtt / 1000;
    }
}

WtServer::Core::Conn* WtServer::Core::accept_conn(const uint8_t* data, size_t len, const SockAddr& remote,
                                                  const SockAddr& local) {
    ngtcp2_pkt_hd hd;
    if (ngtcp2_accept(&hd, data, len) != 0) return nullptr;

    auto c = std::make_unique<Conn>();
    c->core = this;
    c->id = next_conn_id++;
    c->remote = remote;
    c->local = local;
    ngtcp2_path_storage_init(&c->ps, local.sa(), local.len, remote.sa(), remote.len, nullptr);

    ngtcp2_cid scid;
    scid.datalen = SCID_LEN;
    RAND_bytes(scid.data, SCID_LEN);

    ngtcp2_settings settings;
    ngtcp2_settings_default(&settings);
    settings.initial_ts = now_ns();
    settings.token = hd.token;
    settings.tokenlen = hd.tokenlen;
    if (std::getenv("LOCALDESK_NGTCP2_LOG")) {
        settings.log_printf = ngtcp2_log;
    }

    ngtcp2_transport_params params;
    ngtcp2_transport_params_default(&params);
    // The client sends little: requests, settings, control messages.
    params.initial_max_stream_data_bidi_local = 256 * 1024;
    params.initial_max_stream_data_bidi_remote = 256 * 1024;
    params.initial_max_stream_data_uni = 256 * 1024;
    params.initial_max_data = 1024 * 1024;
    params.initial_max_streams_bidi = 100;
    params.initial_max_streams_uni = 100;
    // Drop clients that vanish without closing (iPhone locked, Wi-Fi gone) after 5 s; the
    // 1 s keep-alives stop a healthy but quiet connection from hitting it.
    params.max_idle_timeout = std::chrono::duration_cast<std::chrono::nanoseconds>(IDLE_TIMEOUT).count();
    // Browsers want datagram support for WebTransport.
    params.max_datagram_frame_size = 65535;
    params.original_dcid = hd.dcid;
    params.original_dcid_present = 1;
    params.stateless_reset_token_present = 1;
    ngtcp2_crypto_generate_stateless_reset_token(params.stateless_reset_token, reset_secret, sizeof reset_secret, &scid);

    ngtcp2_path path{{const_cast<sockaddr*>(local.sa()), local.len}, {const_cast<sockaddr*>(remote.sa()), remote.len}, nullptr};
    if (ngtcp2_conn_server_new(&c->conn, &hd.scid, &scid, &path, hd.version, &callbacks, &settings, &params, nullptr,
                               c.get()) != 0) {
        return nullptr;
    }
    ngtcp2_conn_set_keep_alive_timeout(c->conn, std::chrono::duration_cast<std::chrono::nanoseconds>(KEEP_ALIVE).count());

    c->ssl = SSL_new(ssl_ctx);
    if (!c->ssl || ngtcp2_crypto_ossl_configure_server_session(c->ssl) != 0) {
        destroy(*c);
        return nullptr;
    }
    c->ref.get_conn = get_conn;
    c->ref.user_data = c.get();
    SSL_set_app_data(c->ssl, &c->ref);
    SSL_set_accept_state(c->ssl);
    if (ngtcp2_crypto_ossl_ctx_new(&c->octx, c->ssl) != 0) {
        destroy(*c);
        return nullptr;
    }
    ngtcp2_conn_set_tls_native_handle(c->conn, c->octx);
    if (nghttp3_qpack_decoder_new(&c->qpack, 0, 0, nghttp3_mem_default()) != 0) {
        destroy(*c);
        return nullptr;
    }

    register_cid(*c, scid.data, scid.datalen);
    register_cid(*c, hd.dcid.data, hd.dcid.datalen);  // the client uses it until it learns ours
    Conn* raw = c.get();
    conns[c->id] = std::move(c);
    return raw;
}

// `segment` > 0 and < len: `data` is several packets of `segment` bytes (the last may be
// shorter), sent with one call (UDP GSO).
void WtServer::Core::send_packet(Conn& c, const uint8_t* data, size_t len, size_t segment) {
    if (segment && segment < len && !gso) {
        for (size_t off = 0; off < len; off += segment) send_packet(c, data + off, std::min(segment, len - off));
        return;
    }
    iovec iov{const_cast<uint8_t*>(data), len};
    alignas(cmsghdr) char ctrl[CMSG_SPACE(sizeof(in6_pktinfo)) + CMSG_SPACE(sizeof(uint16_t))]{};
    msghdr msg{};
    msg.msg_name = const_cast<sockaddr*>(c.remote.sa());
    msg.msg_namelen = c.remote.len;
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    // Answer from the address the client wrote to.
    msg.msg_control = ctrl;
    msg.msg_controllen = sizeof ctrl;
    cmsghdr* cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = IPPROTO_IPV6;
    cm->cmsg_type = IPV6_PKTINFO;
    cm->cmsg_len = CMSG_LEN(sizeof(in6_pktinfo));
    in6_pktinfo pi{};
    pi.ipi6_addr = reinterpret_cast<const sockaddr_in6*>(&c.local.ss)->sin6_addr;
    std::memcpy(CMSG_DATA(cm), &pi, sizeof pi);
    if (segment && segment < len) {
        cm = CMSG_NXTHDR(&msg, cm);
        cm->cmsg_level = SOL_UDP;
        cm->cmsg_type = UDP_SEGMENT;
        cm->cmsg_len = CMSG_LEN(sizeof(uint16_t));
        auto seg = uint16_t(segment);
        std::memcpy(CMSG_DATA(cm), &seg, sizeof seg);
    } else {
        msg.msg_controllen = CMSG_SPACE(sizeof(in6_pktinfo));
    }
    for (;;) {
        if (sendmsg(fd.get(), &msg, 0) >= 0) return;
        if (errno == EINTR) continue;
        if (segment && segment < len && (errno == EIO || errno == EINVAL || errno == EOPNOTSUPP)) {
            // No GSO here (EIO: the device can't checksum-offload): one packet per call from now on.
            log::info(TARGET, "UDP GSO unavailable ({}), sending packets one by one", std::strerror(errno));
            gso = false;
            return send_packet(c, data, len, segment);
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
            // The socket buffer is full: wait for room (rare; keeps packets in order).
            pollfd p{fd.get(), POLLOUT, 0};
            poll(&p, 1, 10);
            continue;
        }
        log::debug(TARGET, "sendmsg: {}", std::strerror(errno));
        return;
    }
}

void WtServer::Core::write_conn(Conn& c) {
    if (c.dead || !c.conn) return;
    // Packets are written back to back into `batch` and go out with one sendmsg (GSO) while
    // they have the same size; a shorter one ends the run.
    static thread_local std::vector<uint8_t> batch(BURST * MAX_PKT);
    size_t used = 0, segment = 0;
    auto flush = [&] {
        if (used) send_packet(c, batch.data(), used, segment);
        used = segment = 0;
    };
    size_t max = std::min(MAX_PKT, ngtcp2_conn_get_path_max_tx_udp_payload_size(c.conn));
    auto now_tp = Clock::now();
    ngtcp2_tstamp ts = now_ns();
    std::erase_if(c.out, [](const auto& e) { return e.second.closed; });
    for (auto& [_, s] : c.out) s.blocked = false;
    size_t packets = 0;
    auto it = c.out.begin();
    for (;;) {
        // The oldest stream with something to send.
        while (it != c.out.end()) {
            auto& s = it->second;
            bool has_data = !s.closed && (s.off < s.size() || (s.fin && !s.fin_sent));
            if (has_data && !s.blocked && s.not_before <= now_tp) break;
            ++it;
        }
        int64_t sid = -1;
        ngtcp2_vec vec[2];
        size_t nvec = 0;
        uint32_t flags = NGTCP2_WRITE_STREAM_FLAG_MORE;
        OutStream* s = nullptr;
        if (it != c.out.end()) {
            s = &it->second;
            sid = it->first;
            size_t off = s->off;
            if (off < s->head.size()) {
                vec[nvec++] = {s->head.data() + off, s->head.size() - off};
                off = 0;
            } else {
                off -= s->head.size();
            }
            if (s->payload && off < s->payload->size()) {
                vec[nvec++] = {const_cast<uint8_t*>(s->payload->data()) + off, s->payload->size() - off};
            }
            if (s->fin) flags |= NGTCP2_WRITE_STREAM_FLAG_FIN;
        }
        ngtcp2_ssize ndatalen = -1;
        ngtcp2_pkt_info pi{};
        // GSO sends at most 64 KiB per call.
        if (used + max > GSO_MAX_BYTES) flush();
        uint8_t* buf = batch.data() + used;
        auto nwrite = ngtcp2_conn_writev_stream(c.conn, &c.ps.path, &pi, buf, max, &ndatalen, flags, sid,
                                                nvec ? vec : nullptr, nvec, ts);
        if (nwrite < 0) {
            switch (nwrite) {
                case NGTCP2_ERR_STREAM_DATA_BLOCKED:
                    s->blocked = true;
                    continue;
                case NGTCP2_ERR_STREAM_SHUT_WR:
                case NGTCP2_ERR_STREAM_NOT_FOUND:
                    s->blocked = true;  // reset by the client; stream_close cleans up
                    continue;
                case NGTCP2_ERR_WRITE_MORE:
                    s->off += size_t(ndatalen);
                    if (s->off == s->size() && s->fin) {
                        s->fin_sent = true;
                        if (s->counted) std::exchange(s->counted, nullptr)->in_flight--;
                    }
                    continue;
                default:
                    log::debug(TARGET, "writev_stream: {} remote={}", ngtcp2_strerror(int(nwrite)), c.remote.to_string());
                    flush();
                    close_conn(c, 0, ngtcp2_strerror(int(nwrite)));
                    return;
            }
        }
        if (s && ndatalen >= 0) {
            s->off += size_t(ndatalen);
            if (s->off == s->size() && s->fin) {
                s->fin_sent = true;
                if (s->counted) std::exchange(s->counted, nullptr)->in_flight--;
            }
        }
        if (nwrite == 0) break;  // nothing more allowed now (congestion, pacing) or nothing to send
        auto n = size_t(nwrite);
        if (used == 0) {
            segment = n;
            used = n;
        } else if (n == segment) {
            used += n;
        } else if (n < segment) {
            used += n;  // a shorter packet may end a run
            flush();
        } else {
            // Longer than the run's packets: send the run, then start a new one with this packet.
            std::vector<uint8_t> tmp(buf, buf + n);
            flush();
            std::memcpy(batch.data(), tmp.data(), n);
            used = segment = n;
        }
        if (++packets >= BURST) break;
    }
    flush();
    ngtcp2_conn_update_pkt_tx_time(c.conn, ts);
}

void WtServer::Core::close_conn(Conn& c, uint64_t app_error, const char* why) {
    if (!c.conn) return;
    if (!ngtcp2_conn_in_closing_period(c.conn) && !ngtcp2_conn_in_draining_period(c.conn)) {
        ngtcp2_ccerr ccerr;
        ngtcp2_ccerr_default(&ccerr);
        if (app_error) ngtcp2_ccerr_set_application_error(&ccerr, app_error, nullptr, 0);
        uint8_t buf[MAX_PKT];
        ngtcp2_pkt_info pi{};
        auto n = ngtcp2_conn_write_connection_close(c.conn, &c.ps.path, &pi, buf, sizeof buf, &ccerr, now_ns());
        if (n > 0) send_packet(c, buf, size_t(n));
    }
    log::debug(TARGET, "connection closed ({}) remote={}", why, c.remote.to_string());
    destroy(c);
}

// Frees the connection's state; the map entry goes at the end of the loop round.
void WtServer::Core::destroy(Conn& c) {
    c.dead = true;
    for (auto& k : c.cids) by_cid.erase(k);
    c.cids.clear();
    if (c.session) {
        c.session->gone = true;
        c.session->controls->close();
    }
    for (auto& r : c.waiting) r->opened.set_value("connection closed");
    c.waiting.clear();
    for (auto& [_, s] : c.in) {
        if (s.qpack) nghttp3_qpack_stream_context_del(s.qpack);
    }
    c.in.clear();
    c.out.clear();
    if (c.conn) ngtcp2_conn_del(c.conn);
    c.conn = nullptr;
    if (c.ssl) SSL_set_app_data(c.ssl, nullptr);
    if (c.octx) ngtcp2_crypto_ossl_ctx_del(c.octx);
    c.octx = nullptr;
    if (c.ssl) SSL_free(c.ssl);
    c.ssl = nullptr;
    if (c.qpack) nghttp3_qpack_decoder_del(c.qpack);
    c.qpack = nullptr;
}

void WtServer::Core::open_frame(Conn& c, const std::shared_ptr<OpenRequest>& r) {
    if (c.dead) {
        r->opened.set_value("connection closed");
        return;
    }
    c.waiting.push_back(r);
    open_waiting(c);
    write_conn(c);
}

void WtServer::Core::open_waiting(Conn& c) {
    while (!c.waiting.empty()) {
        auto& r = c.waiting.front();
        if (r->cancelled) {
            c.waiting.pop_front();
            continue;
        }
        int64_t id;
        int rv = ngtcp2_conn_open_uni_stream(c.conn, &id, nullptr);
        if (rv == NGTCP2_ERR_STREAM_ID_BLOCKED) return;  // until the client grants more
        if (rv != 0) {
            r->opened.set_value(std::string("opening a stream: ") + ngtcp2_strerror(rv));
            c.waiting.pop_front();
            continue;
        }
        OutStream s{.head = std::move(r->head), .payload = std::move(r->payload)};
        s.not_before = Clock::now() + r->hold;
        s.counted = c.session;
        if (c.session) c.session->in_flight++;
        c.out[id] = std::move(s);
        r->opened.set_value("");
        c.waiting.pop_front();
    }
}

void WtServer::Core::on_stream_data(Conn& c, int64_t id, const uint8_t* data, size_t len, bool fin) {
    bool bidi = (id & 0x2) == 0;
    auto& s = c.in[id];
    if (s.kind == InKind::Ignore) return;
    if (s.kind == InKind::Control) {
        if (!c.session || c.session->controls->closed()) return;
        try {
            c.control_reader.feed(std::span(data, len), [&](const proto::ControlMsg& m) { c.session->controls->push(m); });
        } catch (const std::exception& e) {
            log::debug(TARGET, "control stream ended: {}", e.what());
            c.session->controls->close();
        }
        if (fin) c.session->controls->close();
        return;
    }
    if (s.kind == InKind::Request) {
        on_request(c, id, s, data, len);
        if (fin && id == c.session_stream) c.dead = true;
        return;
    }
    // The first bytes say what the stream is.
    s.buf.insert(s.buf.end(), data, data + len);
    size_t pos = 0;
    uint64_t type;
    if (!get_varint(s.buf, pos, type)) return;
    if (!bidi) {
        // Client uni streams: control (SETTINGS), QPACK encoder/decoder, WebTransport. We use
        // none of them (no dynamic table, no client streams), so they're read and dropped.
        s.kind = InKind::Ignore;
        s.buf.clear();
        return;
    }
    if (type == WT_STREAM_BIDI) {
        uint64_t session_id;
        if (!get_varint(s.buf, pos, session_id)) return;
        if (!c.session || session_id != c.session->session_id || c.control_stream >= 0) {
            s.kind = InKind::Ignore;
            s.buf.clear();
            return;
        }
        s.kind = InKind::Control;
        c.control_stream = id;
        log::debug(TARGET, "control stream open remote={}", c.remote.to_string());
        std::vector<uint8_t> rest(s.buf.begin() + ptrdiff_t(pos), s.buf.end());
        s.buf.clear();
        if (!rest.empty() || fin) on_stream_data(c, id, rest.data(), rest.size(), fin);
        return;
    }
    // An HTTP/3 request: frames from the start.
    s.kind = InKind::Request;
    std::vector<uint8_t> all = std::move(s.buf);
    s.buf.clear();
    on_request(c, id, s, all.data(), all.size());
    if (fin && id == c.session_stream) c.dead = true;
}

void WtServer::Core::on_request(Conn& c, int64_t id, InStream& s, const uint8_t* data, size_t len) {
    if (s.skip) {
        size_t n = size_t(std::min<uint64_t>(s.skip, len));
        s.skip -= n;
        data += n;
        len -= n;
    }
    s.buf.insert(s.buf.end(), data, data + len);
    for (;;) {
        size_t pos = 0;
        uint64_t type, flen;
        if (!get_varint(s.buf, pos, type) || !get_varint(s.buf, pos, flen)) return;
        if (flen > MAX_FRAME) {
            if (type == H3_FRAME_HEADERS && !s.answered) {
                log::debug(TARGET, "request headers of {} bytes remote={}", flen, c.remote.to_string());
                c.dead = true;
                return;
            }
            // Drop it as it arrives instead of buffering it.
            size_t have = std::min<size_t>(s.buf.size() - pos, size_t(flen));
            s.skip = flen - have;
            s.buf.erase(s.buf.begin(), s.buf.begin() + ptrdiff_t(pos + have));
            if (s.skip) return;
            continue;
        }
        if (s.buf.size() - pos < flen) return;
        std::vector<uint8_t> payload(s.buf.begin() + ptrdiff_t(pos), s.buf.begin() + ptrdiff_t(pos + flen));
        s.buf.erase(s.buf.begin(), s.buf.begin() + ptrdiff_t(pos + flen));
        if (type != H3_FRAME_HEADERS || s.answered) continue;  // DATA (capsules) and others: ignored
        s.answered = true;

        // Decode the field section (static table only: we allowed no dynamic table).
        std::map<std::string, std::string> fields;
        if (!s.qpack) nghttp3_qpack_stream_context_new(&s.qpack, id, nghttp3_mem_default());
        const uint8_t* p = payload.data();
        size_t left = payload.size();
        bool ok = true;
        for (;;) {
            nghttp3_qpack_nv nv;
            uint8_t flags = 0;
            auto n = nghttp3_qpack_decoder_read_request(c.qpack, s.qpack, &nv, &flags, p, left, 1);
            if (n < 0) {
                ok = false;
                break;
            }
            p += n;
            left -= size_t(n);
            if (flags & NGHTTP3_QPACK_DECODE_FLAG_EMIT) {
                auto name = nghttp3_rcbuf_get_buf(nv.name), value = nghttp3_rcbuf_get_buf(nv.value);
                fields[std::string(reinterpret_cast<char*>(name.base), name.len)] =
                    std::string(reinterpret_cast<char*>(value.base), value.len);
                nghttp3_rcbuf_decref(nv.name);
                nghttp3_rcbuf_decref(nv.value);
            }
            if (flags & NGHTTP3_QPACK_DECODE_FLAG_FINAL) break;
            if ((flags & NGHTTP3_QPACK_DECODE_FLAG_BLOCKED) || (n == 0 && !(flags & NGHTTP3_QPACK_DECODE_FLAG_EMIT))) {
                ok = false;
                break;
            }
        }
        bool wt = ok && fields[":method"] == "CONNECT" && fields[":protocol"] == "webtransport";
        log::info(TARGET, "session request authority={:?} path={:?}", fields[":authority"], fields[":path"]);
        if (!wt || c.session) {
            // Not WebTransport, or a second session (one per connection): 404, done.
            c.out[id] = OutStream{.head = status_headers(404), .fin = true};
            ngtcp2_conn_shutdown_stream_read(c.conn, 0, id, H3_REQUEST_CANCELLED);
            continue;
        }
        c.out[id] = OutStream{.head = status_headers(200), .fin = false};
        c.session_stream = id;
        c.session = std::make_shared<SessionShared>();
        c.session->conn_id = c.id;
        c.session->core = weak_from_this();
        c.session->session_id = uint64_t(id);
        log::info(TARGET, "client connected (WebTransport) remote={}", c.remote.to_string());
        out->push(std::make_unique<WtPending>(std::make_unique<WtSession>(c.session, c.remote)));
    }
}

WtServer::WtServer(uint16_t port, const std::filesystem::path& cert, const std::filesystem::path& key,
                   std::shared_ptr<Channel<std::unique_ptr<Pending>>> out)
    : core_(std::make_shared<Core>()) {
    auto& c = *core_;
    c.port = port;
    c.out = std::move(out);
    if (ngtcp2_crypto_ossl_init() != 0) fail("ngtcp2_crypto_ossl_init failed");
    RAND_bytes(c.reset_secret, sizeof c.reset_secret);

    c.ssl_ctx = SSL_CTX_new(TLS_server_method());
    if (!c.ssl_ctx) fail("SSL_CTX_new: " + tls::errors());
    SSL_CTX_set_min_proto_version(c.ssl_ctx, TLS1_3_VERSION);
    SSL_CTX_set_max_proto_version(c.ssl_ctx, TLS1_3_VERSION);
    with_context("loading " + cert.string() + " / " + key.string(), [&] {
        if (SSL_CTX_use_certificate_chain_file(c.ssl_ctx, cert.c_str()) != 1) fail(tls::errors());
        if (SSL_CTX_use_PrivateKey_file(c.ssl_ctx, key.c_str(), SSL_FILETYPE_PEM) != 1) fail(tls::errors());
        if (SSL_CTX_check_private_key(c.ssl_ctx) != 1) fail("the key doesn't match the certificate");
    });
    SSL_CTX_set_alpn_select_cb(
        c.ssl_ctx,
        [](SSL*, const unsigned char** sel, unsigned char* sellen, const unsigned char* in, unsigned int inlen, void*) {
            static const unsigned char h3[] = {2, 'h', '3'};
            unsigned char* o = nullptr;
            if (SSL_select_next_proto(&o, sellen, h3, sizeof h3, in, inlen) != OPENSSL_NPN_NEGOTIATED) {
                return SSL_TLSEXT_ERR_ALERT_FATAL;
            }
            *sel = o;
            return SSL_TLSEXT_ERR_OK;
        },
        nullptr);

    auto& cb = c.callbacks;
    cb.recv_client_initial = ngtcp2_crypto_recv_client_initial_cb;
    cb.recv_crypto_data = ngtcp2_crypto_recv_crypto_data_cb;
    cb.encrypt = ngtcp2_crypto_encrypt_cb;
    cb.decrypt = ngtcp2_crypto_decrypt_cb;
    cb.hp_mask = ngtcp2_crypto_hp_mask_cb;
    cb.update_key = ngtcp2_crypto_update_key_cb;
    cb.delete_crypto_aead_ctx = ngtcp2_crypto_delete_crypto_aead_ctx_cb;
    cb.delete_crypto_cipher_ctx = ngtcp2_crypto_delete_crypto_cipher_ctx_cb;
    cb.get_path_challenge_data = ngtcp2_crypto_get_path_challenge_data_cb;
    cb.version_negotiation = ngtcp2_crypto_version_negotiation_cb;
    cb.rand = rand_cb;
    cb.get_new_connection_id = get_new_cid_cb;
    cb.remove_connection_id = remove_cid_cb;
    cb.handshake_completed = handshake_completed_cb;
    cb.recv_stream_data = recv_stream_data_cb;
    cb.stream_close = stream_close_cb;
    cb.stream_reset = stream_reset_cb;
    cb.extend_max_local_streams_uni = extend_max_local_streams_uni_cb;
    cb.extend_max_stream_data = extend_max_stream_data_cb;

    c.fd = Fd(socket(AF_INET6, SOCK_DGRAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (!c.fd) fail_errno("socket");
    int one = 1, zero = 0;
    setsockopt(c.fd.get(), IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
    setsockopt(c.fd.get(), IPPROTO_IPV6, IPV6_RECVPKTINFO, &one, sizeof one);
    sockaddr_in6 addr{};
    addr.sin6_family = AF_INET6;
    addr.sin6_port = htons(port);
    addr.sin6_addr = in6addr_any;
    if (bind(c.fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0) fail_errno("binding udp/" + std::to_string(port));
    log::info(TARGET, "WebTransport listening on udp/{}", port);
    c.thread = std::thread([core = core_.get()] { core->run(); });
}

WtServer::~WtServer() {
    core_->post([core = core_.get()] { core->stopping = true; });
    core_->thread.join();
}

}  // namespace ld::transport
