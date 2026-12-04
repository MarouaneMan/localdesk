#include "common/fd.h"

#include <netinet/in.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>

#include <cerrno>
#include <chrono>
#include <cstring>

#include "common/log.h"

namespace ld {

EventFd::EventFd() : fd_(eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK)) {
    if (!fd_) fail_errno("eventfd");
}

void EventFd::notify() const {
    uint64_t one = 1;
    (void)!::write(fd_.get(), &one, sizeof one);
}

void EventFd::clear() const {
    uint64_t v;
    (void)!::read(fd_.get(), &v, sizeof v);
}

Acceptor::Acceptor(Fd listener, std::string what, Handler on_accept)
    : listener_(std::move(listener)), what_(std::move(what)), on_accept_(std::move(on_accept)) {
    thread_ = std::thread([this] { run(); });
}

Acceptor::~Acceptor() {
    quit_.notify();
    thread_.join();
}

void Acceptor::run() {
    for (;;) {
        pollfd p[2] = {{listener_.get(), POLLIN, 0}, {quit_.get(), POLLIN, 0}};
        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR) continue;
            log::warn("localdesk", "{}: poll: {}", what_, std::strerror(errno));
            return;
        }
        if (p[1].revents) return;
        SockAddr addr;
        addr.len = sizeof addr.ss;
        Fd fd(accept4(listener_.get(), addr.sa(), &addr.len, SOCK_CLOEXEC));
        if (!fd) {
            int e = errno;
            if (e == EINTR || e == EAGAIN || e == ECONNABORTED) continue;
            log::warn("localdesk", "{}: accept: {}", what_, std::strerror(e));
            // Out of fds or memory: the listener stays readable, so back off instead of spinning.
            std::this_thread::sleep_for(std::chrono::milliseconds(200));
            continue;
        }
        try {
            on_accept_(std::move(fd), addr);
        } catch (const std::exception& e) {
            log::warn("localdesk", "{}: {}", what_, e.what());
        }
    }
}

Fd tcp_listen(uint16_t port, const std::string& what) {
    Fd fd(socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!fd) fail_errno("socket for " + what);
    int one = 1, zero = 0;
    setsockopt(fd.get(), SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd.get(), IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
    sockaddr_in6 addr{};
    addr.sin6_family = AF_INET6;
    addr.sin6_port = htons(port);
    addr.sin6_addr = in6addr_any;
    if (bind(fd.get(), reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0 || listen(fd.get(), 64) < 0) {
        fail_errno("binding tcp/" + std::to_string(port) + " for " + what);
    }
    return fd;
}

}  // namespace ld
