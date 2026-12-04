#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

#include <cstring>
#include <filesystem>
#include <thread>

#include "server/status.h"
#include "test.h"

using namespace ld;

namespace {

int connect_to(const std::filesystem::path& p) {
    int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    sockaddr_un a{};
    a.sun_family = AF_UNIX;
    std::strncpy(a.sun_path, p.c_str(), sizeof a.sun_path - 1);
    if (connect(fd, reinterpret_cast<sockaddr*>(&a), sizeof a) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

// Line reader with a 2 s timeout per line.
struct Lines {
    int fd;
    std::string buf;
    std::optional<status::Snapshot> next() {
        for (;;) {
            auto nl = buf.find('\n');
            if (nl != std::string::npos) {
                auto line = buf.substr(0, nl);
                buf.erase(0, nl + 1);
                return status::Snapshot::from_json(line);
            }
            pollfd p{fd, POLLIN, 0};
            if (poll(&p, 1, 2000) <= 0) return std::nullopt;
            char tmp[4096];
            ssize_t n = read(fd, tmp, sizeof tmp);
            if (n <= 0) return std::nullopt;
            buf.append(tmp, size_t(n));
        }
    }
};

bool wait_stop(server::Status& s) {
    for (int i = 0; i < 200; i++) {
        if (s.take_stop()) return true;
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    return false;
}

}  // namespace

TEST(status_clients_get_snapshots_and_can_stop_the_server) {
    auto dir = std::filesystem::temp_directory_path() / std::format("localdesk-status-test-{}", getpid());
    std::filesystem::create_directories(dir);
    auto path = dir / "s.sock";
    {
        auto status = std::make_shared<server::Status>("https://x:8443", std::nullopt);
        status->bind(path);

        int fd = connect_to(path);
        REQUIRE(fd >= 0);
        Lines lines{fd, {}};
        auto first = lines.next();
        REQUIRE(first);
        CHECK(first->page == std::optional<std::string>("https://x:8443"));
        CHECK(first->sessions.empty());

        auto guard = status->session("::ffff:192.168.1.20", "WebSocket");
        auto s = lines.next();
        REQUIRE(s && s->sessions.size() == 1);
        CHECK_EQ(s->sessions[0].remote, std::string("192.168.1.20"));
        guard.reset();
        s = lines.next();
        REQUIRE(s);
        CHECK(s->sessions.empty());

        // Repeated requests from one viewer: one change only.
        status->tv_request("192.168.1.30");
        status->tv_request("192.168.1.30");
        s = lines.next();
        REQUIRE(s);
        CHECK_EQ(s->tv_viewers.size(), 1u);
        status->tv_prune(Clock::duration::zero());
        s = lines.next();
        REQUIRE(s);
        CHECK(s->tv_viewers.empty());

        // A second server on the same path refuses to start.
        auto other = std::make_shared<server::Status>(std::nullopt, std::nullopt);
        CHECK_THROWS(other->bind(path));

        (void)!write(fd, "stop\n", 5);
        CHECK(wait_stop(*status));

        // Write `stop` and hang up right away (what a script does): still a stop.
        int fd2 = connect_to(path);
        REQUIRE(fd2 >= 0);
        (void)!write(fd2, "stop\n", 5);
        close(fd2);
        CHECK(wait_stop(*status));
        close(fd);
    }
    CHECK(!std::filesystem::exists(path));  // removed when the server goes
    std::filesystem::remove_all(dir);
}
