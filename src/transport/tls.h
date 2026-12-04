// TLS over TCP from PEM files (OpenSSL), shared by the WebSocket listener and the page server,
// and a byte stream over a TCP socket with or without TLS.
#pragma once

#include <openssl/ssl.h>

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <span>
#include <string>

#include "common/fd.h"

namespace ld::tls {

struct CtxDeleter {
    void operator()(SSL_CTX* c) const { SSL_CTX_free(c); }
};
using Ctx = std::shared_ptr<SSL_CTX>;

// A server context speaking HTTP/1.1 (ALPN), with the given PEM certificate chain and key.
Ctx server_ctx(const std::filesystem::path& cert, const std::filesystem::path& key);

// The OpenSSL error queue as text (and cleared).
std::string errors();

// A blocking connection: plain TCP, or TLS over it.
class Stream {
public:
    virtual ~Stream() = default;
    // Bytes read; 0 at end of stream. Throws on errors, Timeout on a timeout.
    virtual size_t read(std::span<uint8_t> buf) = 0;
    virtual void write_all(std::span<const uint8_t> buf) = 0;
    void write_all(std::string_view s) { write_all({reinterpret_cast<const uint8_t*>(s.data()), s.size()}); }
};

class TcpStream : public Stream {
public:
    explicit TcpStream(Fd fd) : fd_(std::move(fd)) {}
    size_t read(std::span<uint8_t> buf) override;
    using Stream::write_all;
    void write_all(std::span<const uint8_t> buf) override;

private:
    Fd fd_;
};

// The TLS handshake runs in accept().
class TlsStream : public Stream {
public:
    TlsStream(const Ctx& ctx, Fd fd);
    ~TlsStream() override;
    TlsStream(const TlsStream&) = delete;
    TlsStream& operator=(const TlsStream&) = delete;
    // Server handshake. Throws (with OpenSSL's reason) on failure or timeout.
    void accept();
    size_t read(std::span<uint8_t> buf) override;
    using Stream::write_all;
    void write_all(std::span<const uint8_t> buf) override;
    SSL* ssl() { return ssl_; }
    int fd() const { return fd_.get(); }

private:
    Ctx ctx_;
    Fd fd_;  // declared before ssl_: freed after it
    SSL* ssl_;
};

// Socket read/write timeouts (SO_RCVTIMEO / SO_SNDTIMEO).
void set_timeouts(int fd, std::chrono::milliseconds read, std::chrono::milliseconds write);

}  // namespace ld::tls
