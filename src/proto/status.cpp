#include "proto/status.h"

#include <sys/stat.h>

#include <chrono>
#include <cstdlib>
#include <nlohmann/json.hpp>

namespace ld::status {

using nlohmann::json;

std::string Snapshot::to_json() const {
    json j;
    j["version"] = version;
    j["pid"] = pid;
    j["started"] = started;
    j["page"] = page ? json(*page) : json(nullptr);
    j["tv"] = tv ? json(*tv) : json(nullptr);
    j["tv_running"] = tv_running;
    j["sessions"] = json::array();
    for (const auto& s : sessions) {
        j["sessions"].push_back({{"id", s.id}, {"remote", s.remote}, {"transport", s.transport}, {"since", s.since}});
    }
    j["tv_viewers"] = json::array();
    for (const auto& v : tv_viewers) j["tv_viewers"].push_back({{"ip", v.ip}, {"since", v.since}});
    j["encoder"] = encoder ? json(*encoder) : json(nullptr);
    j["encoders"] = json::array();
    for (const auto& e : encoders) j["encoders"].push_back({{"name", e.name}, {"error", e.error}});
    return j.dump();
}

std::optional<Snapshot> Snapshot::from_json(const std::string& line) {
    try {
        json j = json::parse(line);
        Snapshot s;
        s.version = j.at("version").get<uint32_t>();
        s.pid = j.at("pid").get<uint32_t>();
        s.started = j.at("started").get<uint64_t>();
        if (j.contains("page") && !j["page"].is_null()) s.page = j["page"].get<std::string>();
        if (j.contains("tv") && !j["tv"].is_null()) s.tv = j["tv"].get<std::string>();
        s.tv_running = j.value("tv_running", false);
        for (const auto& x : j.value("sessions", json::array())) {
            s.sessions.push_back({x.at("id").get<uint64_t>(), x.at("remote").get<std::string>(),
                                  x.at("transport").get<std::string>(), x.at("since").get<uint64_t>()});
        }
        for (const auto& x : j.value("tv_viewers", json::array())) {
            s.tv_viewers.push_back({x.at("ip").get<std::string>(), x.at("since").get<uint64_t>()});
        }
        if (j.contains("encoder") && !j["encoder"].is_null()) s.encoder = j["encoder"].get<std::string>();
        for (const auto& x : j.value("encoders", json::array())) {
            s.encoders.push_back({x.at("name").get<std::string>(), x.at("error").get<std::string>()});
        }
        return s;
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

std::filesystem::path socket_path() {
    const char* dir = std::getenv("XDG_RUNTIME_DIR");
    if (dir && *dir) return std::filesystem::path(dir) / "localdesk.sock";
    struct stat st{};
    unsigned uid = stat("/proc/self", &st) == 0 ? st.st_uid : 0;
    return "/tmp/localdesk-" + std::to_string(uid) + ".sock";
}

uint64_t now() {
    using namespace std::chrono;
    return uint64_t(duration_cast<seconds>(system_clock::now().time_since_epoch()).count());
}

}  // namespace ld::status
