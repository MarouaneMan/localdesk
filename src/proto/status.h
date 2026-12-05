// What `localdesk` tells local tools (the tray) about itself, over a Unix socket at
// socket_path(), readable only by the user.
//
// The server writes a Snapshot as one JSON line when a client connects, then another each time
// something changes (a client connects or leaves, the TV stream starts or stops). A client may
// write the line `stop` to shut the server down cleanly (like Ctrl+C).
#pragma once

#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <vector>

namespace ld::status {

// Bumped when a field changes meaning; fields are only added otherwise.
inline constexpr uint32_t VERSION = 1;

// A browser (phone) streaming the screen.
struct SessionInfo {
    uint64_t id = 0;
    std::string remote;     // IP address
    std::string transport;  // "WebSocket" or "WebTransport"
    uint64_t since = 0;     // Unix seconds
    bool operator==(const SessionInfo&) const = default;
};

// A player that fetched the TV playlist or a segment in the last 30 s.
struct TvViewer {
    std::string ip;
    uint64_t since = 0;
    bool operator==(const TvViewer&) const = default;
};

// An encoder `localdesk` can use, or why not (checked at startup, `--source screen` only).
struct EncoderInfo {
    std::string name;   // "nvenc", "vaapi", "x264"
    std::string error;  // empty: it works
    bool operator==(const EncoderInfo&) const = default;
};

struct Snapshot {
    uint32_t version = 0;
    uint32_t pid = 0;
    uint64_t started = 0;             // Unix seconds
    std::optional<std::string> page;  // the web page, when served (--web-port)
    std::optional<std::string> tv;    // the TV channel list (tv.m3u), when on (--hls-port)
    bool tv_running = false;          // the TV encoder runs (someone watched in the last 30 s)
    std::vector<SessionInfo> sessions;
    std::vector<TvViewer> tv_viewers;
    std::optional<std::string> encoder;  // the one in use ("x264"), when capturing the screen
    std::vector<EncoderInfo> encoders;   // every encoder, when capturing the screen
    bool operator==(const Snapshot&) const = default;

    // One line of JSON (the tray reads these field names).
    std::string to_json() const;
    // nullopt if `line` isn't a snapshot.
    static std::optional<Snapshot> from_json(const std::string& line);
};

// $XDG_RUNTIME_DIR/localdesk.sock, or /tmp/localdesk-<uid>.sock without a runtime dir.
std::filesystem::path socket_path();

// Unix seconds now.
uint64_t now();

}  // namespace ld::status
