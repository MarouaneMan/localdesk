// Live status for local tools (the tray): who's connected, whether the TV stream runs, on a
// Unix socket (see proto/status.h). Also takes `stop` from there.
#pragma once

#include <atomic>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "common/sync.h"
#include "proto/status.h"

namespace ld::server {

class Status;

// A phone session; it's listed until the guard is destroyed.
class SessionGuard {
public:
    SessionGuard(std::shared_ptr<Status> s, uint64_t id) : status_(std::move(s)), id_(id) {}
    ~SessionGuard();
    SessionGuard(const SessionGuard&) = delete;
    SessionGuard& operator=(const SessionGuard&) = delete;

private:
    std::shared_ptr<Status> status_;
    uint64_t id_;
};

class Status : public std::enable_shared_from_this<Status> {
public:
    Status(std::optional<std::string> page, std::optional<std::string> tv);
    ~Status();

    void set_tv(std::optional<std::string> tv);
    std::unique_ptr<SessionGuard> session(const std::string& ip, const std::string& transport);
    // A TV player fetched the playlist or a segment.
    void tv_request(const std::string& ip);
    // Forgets TV viewers not seen for `idle`.
    void tv_prune(Clock::duration idle);
    void set_tv_running(bool running);
    status::Snapshot snapshot() const { return snapshot_.get(); }

    // Poked when a status client sent `stop`.
    void set_stop_wakeup(std::shared_ptr<Wakeup> w);
    bool stop_requested() const { return stop_.load(); }
    // Clears the request (tests).
    bool take_stop() { return stop_.exchange(false); }

    // Listens on `path` (0600) until destroyed. A stale socket file from a crashed run is
    // replaced; one that answers means another localdesk runs, which is an error.
    void bind(const std::filesystem::path& path);

private:
    friend class SessionGuard;
    void accept_loop();
    void client(int fd);

    Watch<status::Snapshot> snapshot_;
    std::atomic<uint64_t> next_id_{1};
    // When each TV viewer was last seen (kept here, not in the snapshot, so a request every 2 s
    // doesn't wake every status client).
    std::mutex tv_mutex_;
    std::vector<std::pair<std::string, Clock::time_point>> tv_seen_;
    std::atomic<bool> stop_{false};
    std::mutex wake_mutex_;
    std::shared_ptr<Wakeup> stop_wake_;

    std::filesystem::path path_;
    int listen_fd_ = -1, quit_fd_ = -1;
    std::thread acceptor_;
    std::mutex clients_mutex_;
    std::vector<std::thread> clients_;
    std::vector<int> client_fds_;
    bool quitting_ = false;
};

}  // namespace ld::server
