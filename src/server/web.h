// Serves the web client over HTTPS (TCP --web-port), so one command runs everything. The files
// are built and embedded at build time (scripts/embed_web.py).
#pragma once

#include <cstdint>
#include <memory>
#include <span>
#include <string_view>
#include <thread>

#include "server/http.h"
#include "transport/tls.h"

namespace ld::server {

struct Asset {
    const char* path;  // URL path, e.g. "/index.html"
    const unsigned char* data;
    size_t size;
};
// The built web client (generated web_assets.cpp).
std::span<const Asset> assets();

// Answers one request from the embedded files.
void respond(tls::Stream& w, const http::Request& req);

class WebServer {
public:
    WebServer(uint16_t port, tls::Ctx tls);
    ~WebServer();

private:
    void run();

    int fd_ = -1, quit_ = -1;
    tls::Ctx tls_;
    std::thread thread_;
};

}  // namespace ld::server
