#include "tray/hub.h"

#include <charconv>
#include <format>
#include <fstream>

#include "common/util.h"

namespace ld::tray {

icon::Rgb Model::color() const {
    switch (run.kind) {
        case Run::Failed: return icon::RED;
        case Run::Starting:
        case Run::Stopping: return icon::YELLOW;
        case Run::Stopped: return icon::GREY;
        case Run::Running:
            if (phones() > 0) return icon::BLUE;
            if (tvs() > 0) return icon::ORANGE;
            return icon::GREEN;
    }
    return icon::GREY;
}

std::string Model::summary() const {
    switch (run.kind) {
        case Run::Stopped: return "Stopped";
        case Run::Starting: return "Starting… (screen-share dialog?)";
        case Run::Stopping: return "Stopping…";
        case Run::Failed: return "Failed: " + run.why;
        case Run::Running: {
            std::vector<std::string> parts;
            if (phones() == 1) parts.push_back("1 phone");
            else if (phones() > 1) parts.push_back(std::format("{} phones", phones()));
            if (tvs() == 1) parts.push_back("1 TV");
            else if (tvs() > 1) parts.push_back(std::format("{} TVs", tvs()));
            std::string who;
            for (auto& p : parts) who += (who.empty() ? "" : ", ") + p;
            if (who.empty()) who = "nobody connected";
            return "Running, " + who + (run.ours ? "" : " (started outside the tray)");
        }
    }
    return "";
}

Hub::~Hub() {
    if (log_file_) fclose(log_file_);
}

void Hub::update(const std::function<void(Model&)>& f) {
    f(model);
    for (auto& cb : on_changed) cb();
}

void Hub::log(const std::string& line) {
    if (log_file_) {
        fprintf(log_file_, "%s\n", line.c_str());
        fflush(log_file_);
    }
    if (model.logs.size() == LOG_LINES) model.logs.pop_front();
    model.logs.push_back(line);
    if (on_log) on_log(line);
}

void Hub::rotate_log() {
    auto path = log_path();
    std::error_code ec;
    std::filesystem::create_directories(path.parent_path(), ec);
    for (int i = 2; i >= 1; i--) {
        std::filesystem::rename(std::format("{}.{}", path.string(), i), std::format("{}.{}", path.string(), i + 1), ec);
    }
    std::filesystem::rename(path, path.string() + ".1", ec);
    if (log_file_) fclose(log_file_);
    log_file_ = fopen(path.c_str(), "w");
}

Settings Settings::load(const std::filesystem::path& path) {
    Settings s;
    std::ifstream in(path);
    std::string line;
    while (std::getline(in, line)) {
        auto eq = line.find('=');
        if (line.starts_with('#') || eq == std::string::npos) continue;
        std::string key = line.substr(0, eq), value = line.substr(eq + 1);
        if (key == "encoder" && (value == "auto" || value == "nvenc" || value == "vaapi" || value == "x264")) {
            s.encoder = value;
        } else if (key == "bitrate") {
            uint32_t v = 0;
            auto [end, ec] = std::from_chars(value.data(), value.data() + value.size(), v);
            if (ec == std::errc{} && end == value.data() + value.size() && v >= 500'000 && v <= 200'000'000) s.bitrate = v;
        }
    }
    return s;
}

void Settings::save(const std::filesystem::path& path) const {
    std::filesystem::create_directories(path.parent_path());
    auto tmp = path.string() + ".tmp";
    {
        std::ofstream out(tmp, std::ios::trunc);
        out << "# LocalDesk tray: the settings of the server it starts\n"
            << "encoder=" << encoder << "\n"
            << "bitrate=" << bitrate << "\n";
        if (!out.flush()) fail("writing " + tmp);
    }
    std::filesystem::rename(tmp, path);
}

std::vector<std::string> Settings::args() const { return {"--encoder", encoder, "--bitrate", std::to_string(bitrate)}; }

std::filesystem::path settings_path() { return config_dir() / "tray.conf"; }

void Hub::change_settings(const std::function<void(Settings&)>& f) {
    Settings next = model.settings;
    f(next);
    if (next == model.settings) return;
    try {
        next.save(settings_path());
    } catch (const std::exception& e) {
        note(std::format("saving the settings: {}", e.what()));
    }
    note(std::format("settings: encoder {}, phone bitrate {} Mbit/s", next.encoder, next.bitrate / 1'000'000.0));
    update([&](Model& m) { m.settings = next; });
    if (model.child) {
        note("restarting localdesk with them");
        command(Cmd::Restart);
    } else if (model.run.kind == Run::Failed) {
        command(Cmd::Start);  // e.g. the encoder it failed with was changed
    } else if (model.status) {
        note("localdesk was started outside the tray: they apply when the tray starts it");
    }
}

std::filesystem::path log_path() { return state_dir() / "localdesk.log"; }

std::string ago(uint64_t since) {
    uint64_t now = status::now();
    uint64_t s = now > since ? now - since : 0;
    if (s < 60) return std::format("{} s", s);
    if (s < 3600) return std::format("{} min", s / 60);
    return std::format("{} h {:02}", s / 3600, s / 60 % 60);
}

std::string strip_ansi(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); i++) {
        if (s[i] != '\x1b') {
            out += s[i];
            continue;
        }
        if (i + 1 < s.size() && s[i + 1] == '[') {
            i += 2;
            while (i < s.size() && !std::isalpha(static_cast<unsigned char>(s[i]))) i++;
        }
    }
    return out;
}

}  // namespace ld::tray
