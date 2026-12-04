#include "common/log.h"

#include <unistd.h>

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <vector>

namespace ld::log {
namespace {

struct Rule {
    std::string target;  // empty: the default
    Level level;
};

std::vector<Rule> rules{{"", Level::Info}};
bool color = false;
std::mutex out_mutex;

bool parse_level(std::string_view s, Level& out) {
    if (s == "error") out = Level::Error;
    else if (s == "warn") out = Level::Warn;
    else if (s == "info") out = Level::Info;
    else if (s == "debug") out = Level::Debug;
    else if (s == "trace") out = Level::Trace;
    else return false;
    return true;
}

void parse(std::string_view spec) {
    std::vector<Rule> parsed{{"", Level::Info}};
    while (!spec.empty()) {
        auto comma = spec.find(',');
        auto item = spec.substr(0, comma);
        spec = comma == std::string_view::npos ? std::string_view{} : spec.substr(comma + 1);
        Level level;
        if (auto eq = item.find('='); eq != std::string_view::npos) {
            if (parse_level(item.substr(eq + 1), level)) parsed.push_back({std::string(item.substr(0, eq)), level});
        } else if (parse_level(item, level)) {
            parsed[0].level = level;
        }
    }
    rules = std::move(parsed);
}

const char* name(Level l) {
    switch (l) {
        case Level::Error: return "ERROR";
        case Level::Warn: return " WARN";
        case Level::Info: return " INFO";
        case Level::Debug: return "DEBUG";
        case Level::Trace: return "TRACE";
    }
    return "";
}

const char* ansi(Level l) {
    switch (l) {
        case Level::Error: return "\x1b[31m";
        case Level::Warn: return "\x1b[33m";
        case Level::Info: return "\x1b[32m";
        case Level::Debug: return "\x1b[34m";
        case Level::Trace: return "\x1b[35m";
    }
    return "";
}

}  // namespace

void init(std::string_view fallback) {
    const char* env = std::getenv("LOCALDESK_LOG");
    parse(env && *env ? std::string_view(env) : fallback);
    const char* no_color = std::getenv("NO_COLOR");
    color = isatty(STDOUT_FILENO) && !(no_color && *no_color);
}

bool enabled(Level level, std::string_view target) {
    // The longest matching target rule wins.
    const Rule* best = &rules[0];
    for (const auto& r : rules) {
        if (!r.target.empty() && target.starts_with(r.target) && r.target.size() > best->target.size()) best = &r;
    }
    return level <= best->level;
}

void write(Level level, std::string_view target, std::string_view msg) {
    auto now = std::chrono::system_clock::now();
    auto us = std::chrono::floor<std::chrono::microseconds>(now);
    std::string line;
    if (color) {
        line = std::format("\x1b[2m{:%FT%T}Z\x1b[0m {}{}\x1b[0m \x1b[2m{}:\x1b[0m {}\n", us, ansi(level), name(level), target, msg);
    } else {
        line = std::format("{:%FT%T}Z {} {}: {}\n", us, name(level), target, msg);
    }
    std::lock_guard lock(out_mutex);
    std::fwrite(line.data(), 1, line.size(), stdout);
    std::fflush(stdout);
}

}  // namespace ld::log
