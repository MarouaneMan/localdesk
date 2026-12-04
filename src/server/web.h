// Serves the web client over HTTPS (TCP --web-port), so one command runs everything. The files
// are built and embedded at build time (scripts/embed_web.py).
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string>
#include <string_view>

#include "common/fd.h"
#include "transport/http.h"
#include "transport/tls.h"

namespace ld::server {

struct Asset {
    const char* path;  // URL path, e.g. "/index.html"
    const unsigned char* data;
    size_t size;
};
// The built web client (generated web_assets.cpp).
std::span<const Asset> assets();

// The embedded web client, with the stream port written into index.html (its localdesk-port
// meta tag), so the page connects to the port this server streams on.
class Site {
public:
    // Throws if index.html has no localdesk-port tag (a web build that doesn't match).
    explicit Site(uint16_t stream_port);
    // Answers one request.
    void respond(tls::Stream& w, const http::Request& req) const;

private:
    std::string index_;
};

class WebServer {
public:
    WebServer(uint16_t port, tls::Ctx tls, std::shared_ptr<const Site> site);

private:
    Acceptor acceptor_;
};

}  // namespace ld::server
