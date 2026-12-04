// File descriptors with an owner: Fd closes on destruction, EventFd wakes a poll loop, and
// Acceptor runs an accept loop on its own thread.
#pragma once

#include <unistd.h>

#include <functional>
#include <string>
#include <thread>
#include <utility>

#include "common/util.h"

namespace ld {

// Owns one file descriptor (or none: -1). Move-only, so it's closed exactly once.
class Fd {
public:
    Fd() = default;
    explicit Fd(int fd) : fd_(fd) {}
    Fd(Fd&& o) noexcept : fd_(o.release()) {}
    Fd& operator=(Fd&& o) noexcept {
        if (this != &o) reset(o.release());
        return *this;
    }
    Fd(const Fd&) = delete;
    Fd& operator=(const Fd&) = delete;
    ~Fd() { reset(); }

    int get() const { return fd_; }
    explicit operator bool() const { return fd_ >= 0; }
    // Gives up ownership without closing.
    int release() { return std::exchange(fd_, -1); }
    void reset(int fd = -1) {
        if (fd_ >= 0) ::close(fd_);
        fd_ = fd;
    }

private:
    int fd_ = -1;
};

// An eventfd (non-blocking) to wake a thread that polls it.
class EventFd {
public:
    EventFd();
    int get() const { return fd_.get(); }
    // Makes the fd readable. Safe from any thread.
    void notify() const;
    // Makes it unreadable again (the poller calls this once woken).
    void clear() const;

private:
    Fd fd_;
};

// A TCP listener on [::]:port, IPv4 and IPv6. Throws with `what` in the message.
Fd tcp_listen(uint16_t port, const std::string& what);

// Accepts connections on a listening socket, on its own thread, until destroyed. Each
// connection goes to `on_accept`, which owns the fd; it runs on the accept thread, so it should
// hand the connection off quickly.
class Acceptor {
public:
    using Handler = std::function<void(Fd fd, SockAddr addr)>;
    // `what` names the listener in log lines.
    Acceptor(Fd listener, std::string what, Handler on_accept);
    ~Acceptor();
    Acceptor(const Acceptor&) = delete;
    Acceptor& operator=(const Acceptor&) = delete;

private:
    void run();

    Fd listener_;
    std::string what_;
    Handler on_accept_;
    EventFd quit_;
    std::thread thread_;
};

}  // namespace ld
