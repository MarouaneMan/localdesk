#include "server/web.h"

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "common/log.h"
#include "common/util.h"
#include "server/http.h"

namespace ld::server {
namespace {

constexpr const char* TARGET = "localdesk::web";
constexpr auto HANDSHAKE_TIMEOUT = std::chrono::seconds(10);
// A keep-alive connection with no new request for this long is closed.
constexpr auto IDLE_TIMEOUT = std::chrono::seconds(30);

}  // namespace

void respond(tls::Stream& w, const http::Request& req) {
    if (req.method != "GET" && req.method != "HEAD") return http::simple(w, "405 Method Not Allowed", "Allow: GET, HEAD\r\n");
    std::string path = req.file();
    if (path == "/") path = "/index.html";
    for (const auto& a : assets()) {
        if (path == a.path) {
            // Vite puts a content hash in every file name under /assets/, so those never change.
            const char* cache = path.starts_with("/assets/") ? "public, max-age=31536000, immutable" : "no-cache";
            return http::send(w, req, http::content_type(path), cache, "", {a.data, a.size});
        }
    }
    http::simple(w, "404 Not Found", "");
}

namespace {

void connection(int fd, SockAddr addr, tls::Ctx ctx) {
    auto ms = [](auto d) { return std::chrono::duration_cast<std::chrono::milliseconds>(d); };
    tls::set_timeouts(fd, ms(HANDSHAKE_TIMEOUT), ms(HANDSHAKE_TIMEOUT));
    tls::TlsStream s(ctx, fd);
    // A client that rejects our certificate does so after the server's side of the TLS 1.3
    // handshake is done, so it shows up as the first read failing.
    auto untrusted = [&](const std::string& e) {
        log::info(TARGET,
                  "web: client dropped the TLS connection ({}); does it trust ca.crt from ~/.config/localdesk, and did it "
                  "open the page by name, not IP? remote={}",
                  e, addr.to_string());
    };
    try {
        s.accept();
    } catch (const std::exception& e) {
        if (std::string_view(e.what()).find("timed out") == std::string_view::npos) untrusted(e.what());
        return;
    }
    tls::set_timeouts(fd, ms(IDLE_TIMEOUT), ms(HANDSHAKE_TIMEOUT));
    http::Reader r(s);
    bool first = true;
    try {
        for (;;) {
            std::optional<http::Request> req;
            try {
                req = http::read_request(r);
            } catch (const std::exception& e) {
                if (std::string_view(e.what()) == "timed out") return;  // idle keep-alive
                if (first) untrusted(e.what());
                else log::debug(TARGET, "web: {} remote={}", e.what(), addr.to_string());
                return;
            }
            first = false;
            if (!req) return;  // client closed
            respond(s, *req);
            log::debug(TARGET, "web request remote={} method={} path={}", addr.to_string(), req->method, req->path);
        }
    } catch (const std::exception& e) {
        log::debug(TARGET, "web: {} remote={}", e.what(), addr.to_string());
    }
}

}  // namespace

WebServer::WebServer(uint16_t port, tls::Ctx tls) : tls_(std::move(tls)) {
    fd_ = tcp_listen(port, "the web page");
    quit_ = eventfd(0, EFD_CLOEXEC);
    thread_ = std::thread([this] { run(); });
}

WebServer::~WebServer() {
    uint64_t one = 1;
    (void)!write(quit_, &one, sizeof one);
    thread_.join();
    close(fd_);
    close(quit_);
}

// Accepts connections until destroyed, one thread each (they end on their own: idle timeout).
void WebServer::run() {
    for (;;) {
        pollfd p[2] = {{fd_, POLLIN, 0}, {quit_, POLLIN, 0}};
        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (p[1].revents) return;
        SockAddr addr;
        addr.len = sizeof addr.ss;
        int fd = accept4(fd_, addr.sa(), &addr.len, SOCK_CLOEXEC);
        if (fd < 0) {
            if (errno != EINTR) log::warn(TARGET, "web: tcp accept: {}", std::strerror(errno));
            continue;
        }
        std::thread([fd, addr, ctx = tls_] { connection(fd, addr, ctx); }).detach();
    }
}

}  // namespace ld::server
