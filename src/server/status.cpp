#include "server/status.h"

#include <utility>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <algorithm>
#include <cerrno>
#include <cstring>

#include "common/fd.h"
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
    Fd fd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    auto a = unix_addr(p);
    return fd && connect(fd.get(), reinterpret_cast<sockaddr*>(&a), sizeof a) == 0;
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
    if (!acceptor_) return;
    {
        std::lock_guard lock(clients_mutex_);
        quitting_ = true;
        for (auto& c : clients_) shutdown(c->fd.get(), SHUT_RDWR);  // ends the readers
    }
    snapshot_.close();  // ends the writers
    acceptor_.reset();
    for (auto& c : clients_) c->thread.join();
    std::error_code ec;
    std::filesystem::remove(path_, ec);
}

void Status::set_tv(std::optional<std::string> tv) {
    snapshot_.modify([&](status::Snapshot& s) { s.tv = std::move(tv); });
}

void Status::set_encoders(std::string in_use, std::vector<status::EncoderInfo> all) {
    snapshot_.modify([&](status::Snapshot& s) {
        s.encoder = std::move(in_use);
        s.encoders = std::move(all);
    });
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
    Fd fd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    if (!fd) fail_errno("status socket");
    auto a = unix_addr(path);
    if (::bind(fd.get(), reinterpret_cast<sockaddr*>(&a), sizeof a) < 0 || listen(fd.get(), 16) < 0) {
        fail_errno("binding " + path.string());
    }
    chmod(path.c_str(), 0600);
    path_ = path;
    acceptor_ = std::make_unique<Acceptor>(std::move(fd), "status socket", [this](Fd fd, SockAddr) { add_client(std::move(fd)); });
}

void Status::add_client(Fd fd) {
    std::lock_guard lock(clients_mutex_);
    if (quitting_) return;
    // Join the clients that have finished, so threads don't pile up over a long run.
    std::erase_if(clients_, [](const std::unique_ptr<Client>& c) {
        if (!c->done) return false;
        c->thread.join();
        return true;
    });
    auto& c = clients_.emplace_back(std::make_unique<Client>());
    c->fd = std::move(fd);
    c->thread = std::thread([this, c = c.get()] {
        client(c->fd.get());
        c->done = true;
    });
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
}

}  // namespace ld::server
