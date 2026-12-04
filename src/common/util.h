// Errors, byte buffers, paths and socket addresses shared by the binaries.
#pragma once

#include <netinet/in.h>
#include <sys/socket.h>

#include <cstdint>
#include <filesystem>
#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

namespace ld {

// An error with context, printed like anyhow's "{:#}": "outer: inner: cause".
struct Error : std::runtime_error {
    using std::runtime_error::runtime_error;
};

[[noreturn]] void fail(const std::string& msg);
// errno as text: "msg: strerror(errno)".
[[noreturn]] void fail_errno(const std::string& msg);

// Runs f; an exception from it is rethrown with `context` in front.
template <class F>
auto with_context(const std::string& context, F&& f) -> decltype(f()) {
    try {
        return f();
    } catch (const std::exception& e) {
        throw Error(context + ": " + e.what());
    }
}

// Immutable shared bytes (a compressed frame, a segment).
using Bytes = std::shared_ptr<const std::vector<uint8_t>>;
inline Bytes make_bytes(std::vector<uint8_t> v) { return std::make_shared<const std::vector<uint8_t>>(std::move(v)); }

// $XDG_<var> or ~/<fallback>.
std::filesystem::path xdg_dir(const char* var, const char* fallback);
// $XDG_CONFIG_HOME/localdesk (default ~/.config/localdesk): certificates.
std::filesystem::path config_dir();
// $XDG_STATE_HOME/localdesk (default ~/.local/state/localdesk).
std::filesystem::path state_dir();

std::string read_file(const std::filesystem::path& p);
void write_file(const std::filesystem::path& p, const std::string& data);

// This machine's mDNS name (<hostname>.local).
std::string local_name();

// A socket address (IPv4 or IPv6).
struct SockAddr {
    sockaddr_storage ss{};
    socklen_t len = 0;

    const sockaddr* sa() const { return reinterpret_cast<const sockaddr*>(&ss); }
    sockaddr* sa() { return reinterpret_cast<sockaddr*>(&ss); }
    // "192.168.1.20:52144" or "[fe80::1]:52144"; IPv4-mapped IPv6 shown as IPv4.
    std::string to_string() const;
    // The IP alone, IPv4-mapped shown as IPv4.
    std::string ip() const;
};

// A TCP listener on [::]:port, IPv4 and IPv6. Throws with `what` in the message.
int tcp_listen(uint16_t port, const std::string& what);

}  // namespace ld
