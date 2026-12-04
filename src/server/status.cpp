#include "server/status.h"

#include <utility>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>
#include <unistd.h>

#include "common/log.h"
#include "common/util.h"

namespace ld::server {
namespace {

constexpr const char* TARGET = "localdesk::status";

sockaddr_un unix_addr(const std::filesystem::path& p) {
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, p.c_str(), sizeof a.sun_path - 1);
    return a;
}

// An IPv4 address the dual-stack socket reported as IPv4-mapped IPv6 shows as plain IPv4.
std::string plain_ip(const std::string& ip) { return ip.starts_with("::ffff:") && ip.find('.') != std::string::npos ? ip.substr(7) : ip; }

bool answers(const std::filesystem::path& p) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    auto a = unix_addr(p);
    bool ok = connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
    close(fd);
    return ok;
}

}  // namespace

SessionGuard::~SessionGuard() {
    status_->snapshot_.modify([&](status::Snapshot& s) { std::erase_if(s.sessions, [&](auto& x) { return x.id == id_; }); });
}

Status::Status(std::optional<std::string> page, std::optional<std::string> tv) {
    status::Snapshot s;
    s.version = status::VERSION;
    s.pid = uint32_t(getpid());
    s.started = status::now();
    s.page = std::move(page);
    s.tv = std::move(tv);
    snapshot_.set(std::move(s));
}

Status::~Status() {
    if (listen_fd_ < 0) return;
    {
        std::lock_guard lock(clients_mutex_);
        quitting_ = true;
        for (int fd : client_fds_) shutdown(fd, SHUT_RDWR);
    }
    uint64_t one = 1;
    (void)!write(quit_fd_, &one, sizeof one);
    snapshot_.close();  // ends the client writers
    acceptor_.join();
    for (auto& t : clients_) t.join();
    close(listen_fd_);
    close(quit_fd_);
    std::error_code ec;
    std::filesystem::remove(path_, ec);
}

void Status::set_tv(std::optional<std::string> tv) {
    snapshot_.modify([&](status::Snapshot& s) { s.tv = std::move(tv); });
}

std::unique_ptr<SessionGuard> Status::session(const std::string& addr, const std::string& transport) {
    auto ip = plain_ip(addr);
    uint64_t id = next_id_++;
    snapshot_.modify([&](status::Snapshot& s) { s.sessions.push_back({id, ip, transport, status::now()}); });
    return std::make_unique<SessionGuard>(shared_from_this(), id);
}

void Status::tv_request(const std::string& addr) {
    auto ip = plain_ip(addr);
    {
        std::lock_guard lock(tv_mutex_);
        for (auto& [i, t] : tv_seen_) {
            if (i == ip) {
                t = Clock::now();
                return;
            }
        }
        tv_seen_.emplace_back(ip, Clock::now());
    }
    snapshot_.modify([&](status::Snapshot& s) { s.tv_viewers.push_back({ip, status::now()}); });
}

void Status::tv_prune(Clock::duration idle) {
    std::vector<std::string> keep;
    {
        std::lock_guard lock(tv_mutex_);
        size_t before = tv_seen_.size();
        auto now = Clock::now();
        std::erase_if(tv_seen_, [&](auto& e) { return now - e.second >= idle; });
        if (tv_seen_.size() == before) return;
        for (auto& [ip, _] : tv_seen_) keep.push_back(ip);
    }
    snapshot_.modify([&](status::Snapshot& s) {
        std::erase_if(s.tv_viewers, [&](auto& v) { return std::ranges::find(keep, v.ip) == keep.end(); });
    });
}

void Status::set_tv_running(bool running) {
    snapshot_.modify_if([&](status::Snapshot& s) { return std::exchange(s.tv_running, running) != running; });
}

void Status::set_stop_wakeup(std::shared_ptr<Wakeup> w) {
    std::lock_guard lock(wake_mutex_);
    stop_wake_ = std::move(w);
}

void Status::bind(const std::filesystem::path& path) {
    if (std::filesystem::exists(path)) {
        if (answers(path)) fail("another localdesk is running (" + path.string() + " answers)");
        std::error_code ec;
        std::filesystem::remove(path, ec);
    }
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    auto a = unix_addr(path);
    if (::bind(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0 || listen(fd, 16) < 0) {
        int e = errno;
        close(fd);
        errno = e;
        fail_errno("binding " + path.string());
    }
    chmod(path.c_str(), 0600);
    path_ = path;
    listen_fd_ = fd;
    quit_fd_ = eventfd(0, EFD_CLOEXEC);
    acceptor_ = std::thread([this] { accept_loop(); });
}

void Status::accept_loop() {
    for (;;) {
        pollfd p[2] = {{listen_fd_, POLLIN, 0}, {quit_fd_, POLLIN, 0}};
        if (poll(p, 2, -1) < 0) {
            if (errno == EINTR) continue;
            return;
        }
        if (p[1].revents) return;
        int fd = accept4(listen_fd_, nullptr, nullptr, SOCK_CLOEXEC);
        if (fd < 0) {
            log::warn(TARGET, "status socket: accept: {}", std::strerror(errno));
            std::this_thread::sleep_for(std::chrono::seconds(1));
            continue;
        }
        std::lock_guard lock(clients_mutex_);
        if (quitting_) {
            close(fd);
            return;
        }
        client_fds_.push_back(fd);
        clients_.emplace_back([this, fd] { client(fd); });
    }
}

void Status::client(int fd) {
    // Commands are read on their own: a client may write `stop` and hang up at once, and then
    // our first snapshot write fails; the command must still be seen.
    std::thread reader([this, fd] {
        std::string buf;
        char tmp[256];
        for (;;) {
            ssize_t n = recv(fd, tmp, sizeof tmp, 0);
            if (n <= 0) return;
            buf.append(tmp, size_t(n));
            size_t nl;
            while ((nl = buf.find('\n')) != std::string::npos) {
                std::string cmd = buf.substr(0, nl);
                buf.erase(0, nl + 1);
                while (!cmd.empty() && std::isspace(static_cast<unsigned char>(cmd.back()))) cmd.pop_back();
                if (cmd == "stop") {
                    log::info(TARGET, "stop requested over the status socket");
                    stop_ = true;
                    std::lock_guard lock(wake_mutex_);
                    if (stop_wake_) stop_wake_->notify();
                } else {
                    log::debug(TARGET, "status client: unknown command \"{}\"", cmd);
                }
            }
        }
    });
    uint64_t seen = 0;
    auto [snap, version] = snapshot_.get_versioned();
    seen = version;
    for (;;) {
        std::string line = snap.to_json() + "\n";
        if (send(fd, line.data(), line.size(), MSG_NOSIGNAL) < ssize_t(line.size())) break;
        if (!snapshot_.wait_changed(seen)) break;  // closed: shutting down
        snap = snapshot_.get();
    }
    shutdown(fd, SHUT_RDWR);
    reader.join();
    std::lock_guard lock(clients_mutex_);
    std::erase(client_fds_, fd);
    close(fd);
}

}  // namespace ld::server
