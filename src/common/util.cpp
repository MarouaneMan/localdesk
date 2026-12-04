#include "common/util.h"

#include <arpa/inet.h>
#include <unistd.h>

#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <sstream>

namespace ld {

void fail(const std::string& msg) { throw Error(msg); }

void fail_errno(const std::string& msg) { throw Error(msg + ": " + std::strerror(errno)); }

std::filesystem::path xdg_dir(const char* var, const char* fallback) {
    const char* v = std::getenv(var);
    if (v && *v) return v;
    const char* home = std::getenv("HOME");
    return std::filesystem::path(home ? home : "") / fallback;
}

std::filesystem::path config_dir() { return xdg_dir("XDG_CONFIG_HOME", ".config") / "localdesk"; }

std::filesystem::path state_dir() { return xdg_dir("XDG_STATE_HOME", ".local/state") / "localdesk"; }

std::string read_file(const std::filesystem::path& p) {
    std::ifstream f(p, std::ios::binary);
    if (!f) fail_errno("reading " + p.string());
    std::stringstream ss;
    ss << f.rdbuf();
    return ss.str();
}

void write_file(const std::filesystem::path& p, const std::string& data) {
    std::ofstream f(p, std::ios::binary | std::ios::trunc);
    if (!f) fail_errno("writing " + p.string());
    f << data;
    if (!f) fail_errno("writing " + p.string());
}

std::string local_name() {
    try {
        std::string h = read_file("/proc/sys/kernel/hostname");
        while (!h.empty() && (h.back() == '\n' || h.back() == ' ')) h.pop_back();
        return h + ".local";
    } catch (...) {
        return "<hostname>.local";
    }
}

std::string SockAddr::ip() const {
    char buf[INET6_ADDRSTRLEN] = {};
    if (ss.ss_family == AF_INET) {
        auto* a = reinterpret_cast<const sockaddr_in*>(&ss);
        inet_ntop(AF_INET, &a->sin_addr, buf, sizeof buf);
    } else if (ss.ss_family == AF_INET6) {
        auto* a = reinterpret_cast<const sockaddr_in6*>(&ss);
        if (IN6_IS_ADDR_V4MAPPED(&a->sin6_addr)) {
            inet_ntop(AF_INET, &a->sin6_addr.s6_addr[12], buf, sizeof buf);
        } else {
            inet_ntop(AF_INET6, &a->sin6_addr, buf, sizeof buf);
        }
    }
    return buf;
}

std::string SockAddr::to_string() const {
    uint16_t port = 0;
    bool v6 = false;
    if (ss.ss_family == AF_INET) {
        port = ntohs(reinterpret_cast<const sockaddr_in*>(&ss)->sin_port);
    } else if (ss.ss_family == AF_INET6) {
        auto* a = reinterpret_cast<const sockaddr_in6*>(&ss);
        port = ntohs(a->sin6_port);
        v6 = !IN6_IS_ADDR_V4MAPPED(&a->sin6_addr);
    }
    // Rust printed IPv4-mapped peers of a [::] socket as [::ffff:a.b.c.d]:port; the plain
    // IPv4 form reads better and is what the status socket shows anyway.
    return v6 ? "[" + ip() + "]:" + std::to_string(port) : ip() + ":" + std::to_string(port);
}

int tcp_listen(uint16_t port, const std::string& what) {
    int fd = socket(AF_INET6, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0) fail_errno("socket for " + what);
    int one = 1, zero = 0;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &zero, sizeof zero);
    sockaddr_in6 addr{};
    addr.sin6_family = AF_INET6;
    addr.sin6_port = htons(port);
    addr.sin6_addr = in6addr_any;
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof addr) < 0 || listen(fd, 64) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        fail_errno("binding tcp/" + std::to_string(port) + " for " + what);
    }
    return fd;
}

}  // namespace ld
