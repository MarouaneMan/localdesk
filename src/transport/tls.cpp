#include "transport/tls.h"

#include <openssl/err.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>

#include "common/util.h"

namespace ld::tls {

std::string errors() {
    std::string out;
    while (unsigned long e = ERR_get_error()) {
        char buf[256];
        ERR_error_string_n(e, buf, sizeof buf);
        if (!out.empty()) out += "; ";
        out += buf;
    }
    return out.empty() ? "unknown TLS error" : out;
}

static int select_http11(SSL*, const unsigned char** out, unsigned char* outlen, const unsigned char* in,
                         unsigned int inlen, void*) {
    static const unsigned char proto[] = {8, 'h', 't', 't', 'p', '/', '1', '.', '1'};
    unsigned char* sel = nullptr;
    if (SSL_select_next_proto(&sel, outlen, proto, sizeof proto, in, inlen) != OPENSSL_NPN_NEGOTIATED) {
        return SSL_TLSEXT_ERR_NOACK;
    }
    *out = sel;
    return SSL_TLSEXT_ERR_OK;
}

Ctx server_ctx(const std::filesystem::path& cert, const std::filesystem::path& key) {
    Ctx ctx(SSL_CTX_new(TLS_server_method()), CtxDeleter{});
    if (!ctx) fail("SSL_CTX_new: " + errors());
    SSL_CTX_set_min_proto_version(ctx.get(), TLS1_2_VERSION);
    if (SSL_CTX_use_certificate_chain_file(ctx.get(), cert.c_str()) != 1) fail("loading " + cert.string() + ": " + errors());
    if (SSL_CTX_use_PrivateKey_file(ctx.get(), key.c_str(), SSL_FILETYPE_PEM) != 1) {
        fail("loading " + key.string() + ": " + errors());
    }
    if (SSL_CTX_check_private_key(ctx.get()) != 1) fail(key.string() + " doesn't match " + cert.string());
    SSL_CTX_set_alpn_select_cb(ctx.get(), select_http11, nullptr);
    SSL_CTX_set_mode(ctx.get(), SSL_MODE_ENABLE_PARTIAL_WRITE | SSL_MODE_ACCEPT_MOVING_WRITE_BUFFER);
    return ctx;
}

void set_timeouts(int fd, std::chrono::milliseconds read, std::chrono::milliseconds write) {
    auto tv = [](std::chrono::milliseconds ms) {
        timeval t{};
        t.tv_sec = ms.count() / 1000;
        t.tv_usec = (ms.count() % 1000) * 1000;
        return t;
    };
    timeval r = tv(read), w = tv(write);
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &r, sizeof r);
    setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &w, sizeof w);
}

TcpStream::~TcpStream() { close(fd_); }

size_t TcpStream::read(std::span<uint8_t> buf) {
    for (;;) {
        ssize_t n = ::recv(fd_, buf.data(), buf.size(), 0);
        if (n >= 0) return size_t(n);
        if (errno == EINTR) continue;
        if (errno == EAGAIN) fail("timed out");
        fail_errno("read");
    }
}

void TcpStream::write_all(std::span<const uint8_t> buf) {
    while (!buf.empty()) {
        ssize_t n = ::send(fd_, buf.data(), buf.size(), MSG_NOSIGNAL);
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN) fail("write timed out");
            fail_errno("write");
        }
        buf = buf.subspan(size_t(n));
    }
}

TlsStream::TlsStream(const Ctx& ctx, int fd) : ctx_(ctx), ssl_(SSL_new(ctx.get())), fd_(fd) {
    if (!ssl_) {
        close(fd);
        fail("SSL_new: " + errors());
    }
    SSL_set_fd(ssl_, fd);
}

TlsStream::~TlsStream() {
    SSL_free(ssl_);
    close(fd_);
}

void TlsStream::accept() {
    ERR_clear_error();
    int r = SSL_accept(ssl_);
    if (r != 1) {
        int e = SSL_get_error(ssl_, r);
        if (e == SSL_ERROR_SYSCALL && (errno == EAGAIN || errno == EWOULDBLOCK)) fail("handshake timed out");
        if (e == SSL_ERROR_SYSCALL) fail(errno ? std::string("TLS handshake: ") + std::strerror(errno) : "TLS handshake: connection closed");
        fail("TLS handshake: " + errors());
    }
}

size_t TlsStream::read(std::span<uint8_t> buf) {
    ERR_clear_error();
    int n = SSL_read(ssl_, buf.data(), int(buf.size()));
    if (n > 0) return size_t(n);
    int e = SSL_get_error(ssl_, n);
    if (e == SSL_ERROR_ZERO_RETURN) return 0;
    if (e == SSL_ERROR_SYSCALL) {
        if (errno == EAGAIN || errno == EWOULDBLOCK) fail("timed out");
        if (errno == 0) return 0;  // closed without close_notify
        fail_errno("TLS read");
    }
    fail("TLS read: " + errors());
}

void TlsStream::write_all(std::span<const uint8_t> buf) {
    while (!buf.empty()) {
        ERR_clear_error();
        int n = SSL_write(ssl_, buf.data(), int(buf.size()));
        if (n <= 0) {
            int e = SSL_get_error(ssl_, n);
            if (e == SSL_ERROR_SYSCALL && (errno == EAGAIN || errno == EWOULDBLOCK)) fail("TLS write timed out");
            if (e == SSL_ERROR_SYSCALL) fail_errno("TLS write");
            fail("TLS write: " + errors());
        }
        buf = buf.subspan(size_t(n));
    }
}

}  // namespace ld::tls
