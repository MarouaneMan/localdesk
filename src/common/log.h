// Logging in the format the Rust version printed (tracing's default), which the tray's log
// view relies on (it looks for " WARN " and " ERROR "):
//
//   2026-11-14T18:00:01.102345Z  INFO transport: WebTransport listening on udp/4433
//
// Lines go to stdout. LOCALDESK_LOG filters: a level ("debug"), or a default level plus
// per-target levels ("info,transport=debug"); a target matches its prefix. NO_COLOR or a
// non-terminal stdout turns colors off.
#pragma once

#include <format>
#include <string>
#include <string_view>

namespace ld::log {

enum class Level { Error = 1, Warn, Info, Debug, Trace };

// Reads LOCALDESK_LOG; `fallback` is the filter when it isn't set.
void init(std::string_view fallback = "info");
bool enabled(Level level, std::string_view target);
void write(Level level, std::string_view target, std::string_view msg);

template <class... A>
void error(std::string_view target, std::format_string<A...> f, A&&... a) {
    if (enabled(Level::Error, target)) write(Level::Error, target, std::format(f, std::forward<A>(a)...));
}
template <class... A>
void warn(std::string_view target, std::format_string<A...> f, A&&... a) {
    if (enabled(Level::Warn, target)) write(Level::Warn, target, std::format(f, std::forward<A>(a)...));
}
template <class... A>
void info(std::string_view target, std::format_string<A...> f, A&&... a) {
    if (enabled(Level::Info, target)) write(Level::Info, target, std::format(f, std::forward<A>(a)...));
}
template <class... A>
void debug(std::string_view target, std::format_string<A...> f, A&&... a) {
    if (enabled(Level::Debug, target)) write(Level::Debug, target, std::format(f, std::forward<A>(a)...));
}

}  // namespace ld::log
