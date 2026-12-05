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

// What the tray passes to the servers it starts, kept in settings_path() as key=value lines.
// A server started in a terminal uses its own flags.
struct Settings {
    std::string encoder = "auto";   // --encoder: auto, nvenc, vaapi, x264
    uint32_t bitrate = 16'000'000;  // --bitrate (the phones' stream), bit/s
    bool operator==(const Settings&) const = default;

    // Defaults for a missing file, and for unknown keys or bad values.
    static Settings load(const std::filesystem::path& path);
    // Throws on failure.
    void save(const std::filesystem::path& path) const;
    // The server's arguments for these settings.
    std::vector<std::string> args() const;
};

// $XDG_CONFIG_HOME/localdesk/tray.conf (default ~/.config/...).
std::filesystem::path settings_path();

struct Model {
    Run run;
    Settings settings;
    // The encoders the last server could use (kept after it stops, for the menu).
    std::vector<status::EncoderInfo> encoders;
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

// Restart: stop our server and start it again (new settings); nothing if it isn't ours.
enum class Cmd { Start, Stop, Restart, Quit };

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
    // Changes the settings, saves them, and restarts our server with them if it runs.
    void change_settings(const std::function<void(Settings&)>& f);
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
