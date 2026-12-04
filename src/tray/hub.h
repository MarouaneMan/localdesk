// State shared by the tray menu, the window and the supervisor, and the plumbing that tells
// the first two when it changes. Everything runs on the GLib main loop (one thread), so there's
// no locking.
#pragma once

#include <cstdio>
#include <deque>
#include <filesystem>
#include <functional>
#include <optional>
#include <string>
#include <vector>

#include "proto/status.h"
#include "tray/icon.h"

namespace ld::tray {

// Log lines kept in memory for the window.
inline constexpr size_t LOG_LINES = 5000;

struct Run {
    enum Kind {
        Stopped,
        // Our child runs but hasn't answered on the status socket yet (e.g. GNOME's share dialog
        // is up).
        Starting,
        // The status socket answers. `ours`: we started it (its logs are ours).
        Running,
        Stopping,
        // Our child exited on its own with an error.
        Failed,
    } kind = Stopped;
    bool ours = false;    // Running
    std::string why;      // Failed
    bool operator==(const Run&) const = default;
};

struct Model {
    Run run;
    // The server's latest snapshot while its status socket answers.
    std::optional<status::Snapshot> status;
    // Our child's pid, if we started one that still runs.
    std::optional<uint32_t> child;
    std::deque<std::string> logs;

    size_t phones() const { return status ? status->sessions.size() : 0; }
    size_t tvs() const { return status ? status->tv_viewers.size() : 0; }
    // Icon color: red failed, yellow starting/stopping, grey stopped, blue a phone is connected,
    // orange the TV is watching, green running with nobody.
    icon::Rgb color() const;
    uint32_t viewers() const { return uint32_t(phones() + tvs()); }
    // One line for the menu, tooltip and window.
    std::string summary() const;
    bool is_up() const { return run.kind == Run::Starting || run.kind == Run::Running || run.kind == Run::Stopping; }
};

enum class Cmd { Start, Stop, Quit };

class Hub {
public:
    Model model;
    // Set by main: the tray and the window listen.
    std::vector<std::function<void()>> on_changed;
    std::function<void(const std::string&)> on_log;
    // Open the window, with the XDG activation token of the click that asked for it.
    std::function<void(std::optional<std::string>)> show;
    std::function<void()> quit;
    // Commands for the supervisor.
    std::function<void(Cmd)> command;

    Hub() = default;
    ~Hub();
    Hub(const Hub&) = delete;  // owns the log FILE*
    Hub& operator=(const Hub&) = delete;
    // Changes the model and refreshes the tray and the window.
    void update(const std::function<void(Model&)>& f);
    // A log line: to the file, the ring, the window.
    void log(const std::string& line);
    // The tray's own messages, marked as such.
    void note(const std::string& msg) { log("[tray] " + msg); }
    // Starts a new log file for a run, keeping the last 3 as .1 … .3.
    void rotate_log();

private:
    FILE* log_file_ = nullptr;
};

// $XDG_STATE_HOME/localdesk/localdesk.log (default ~/.local/state/...).
std::filesystem::path log_path();
// "3 s", "3 min", "1 h 05", from Unix seconds `since` to now.
std::string ago(uint64_t since);
// Removes ANSI escape sequences (in case something prints colors despite NO_COLOR).
std::string strip_ansi(const std::string& s);

}  // namespace ld::tray
