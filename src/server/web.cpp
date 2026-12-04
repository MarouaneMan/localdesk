#include "server/web.h"

#include "common/fd.h"
#include "common/log.h"
#include "common/util.h"
#include "transport/http.h"

namespace ld::server {
namespace {

constexpr const char* TARGET = "localdesk::web";
constexpr auto HANDSHAKE_TIMEOUT = std::chrono::seconds(10);
// A keep-alive connection with no new request for this long is closed.
constexpr auto IDLE_TIMEOUT = std::chrono::seconds(30);

}  // namespace

Site::Site(uint16_t stream_port) {
    constexpr std::string_view TAG = R"(name="localdesk-port" content=")";
    for (const auto& a : assets()) {
        if (std::string_view(a.path) == "/index.html") index_.assign(reinterpret_cast<const char*>(a.data), a.size);
    }
    auto at = index_.find(TAG);
    auto end = at == std::string::npos ? at : index_.find('"', at + TAG.size());
    if (end == std::string::npos) fail("the embedded index.html has no localdesk-port meta tag");
    index_.replace(at + TAG.size(), end - at - TAG.size(), std::to_string(stream_port));
}

void Site::respond(tls::Stream& w, const http::Request& req) const {
    if (req.method != "GET" && req.method != "HEAD") return http::simple(w, "405 Method Not Allowed", "Allow: GET, HEAD\r\n");
    std::string path = req.file();
    if (path == "/" || path == "/index.html") {
        return http::send(w, req, http::content_type(".html"), "no-cache", "",
                          {reinterpret_cast<const uint8_t*>(index_.data()), index_.size()});
    }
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

void connection(Fd owned, SockAddr addr, tls::Ctx ctx, const Site& site) {
    int fd = owned.get();  // still open: the stream below owns it
    auto ms = [](auto d) { return std::chrono::duration_cast<std::chrono::milliseconds>(d); };
    tls::set_timeouts(fd, ms(HANDSHAKE_TIMEOUT), ms(HANDSHAKE_TIMEOUT));
    tls::TlsStream s(ctx, std::move(owned));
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
    } catch (const Timeout&) {
        return;
    } catch (const std::exception& e) {
        untrusted(e.what());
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
            } catch (const Timeout&) {
                return;  // idle keep-alive
            } catch (const http::BadRequest& e) {
                log::debug(TARGET, "web: {} remote={}", e.what(), addr.to_string());
                return;
            } catch (const std::exception& e) {
                if (first) untrusted(e.what());
                else log::debug(TARGET, "web: {} remote={}", e.what(), addr.to_string());
                return;
            }
            first = false;
            if (!req) return;  // client closed
            site.respond(s, *req);
            log::debug(TARGET, "web request remote={} method={} path={}", addr.to_string(), req->method, req->path);
        }
    } catch (const std::exception& e) {
        log::debug(TARGET, "web: {} remote={}", e.what(), addr.to_string());
    }
}

}  // namespace

// One thread per connection; they end on their own (idle timeout).
WebServer::WebServer(uint16_t port, tls::Ctx tls, std::shared_ptr<const Site> site)
    : acceptor_(tcp_listen(port, "the web page"), "web", [ctx = std::move(tls), site = std::move(site)](Fd fd, SockAddr addr) {
          // Each connection holds the site, so it stays valid however long the thread runs.
          std::thread([fd = std::move(fd), addr, ctx, site]() mutable { connection(std::move(fd), addr, ctx, *site); }).detach();
      }) {}

}  // namespace ld::server
