#include <unistd.h>

#include <cstdio>
#include <filesystem>
#include <fstream>

#include "test.h"
#include "tray/hub.h"
#include "tray/icon.h"

using namespace ld::tray;

namespace {

Model running(size_t phones, size_t tvs) {
    ld::status::Snapshot s;
    for (size_t i = 0; i < phones; i++) s.sessions.push_back({i, "1.2.3.4", "WebSocket", 0});
    for (size_t i = 0; i < tvs; i++) s.tv_viewers.push_back({"1.2.3.5", 0});
    Model m;
    m.run = {Run::Running, true};
    m.status = s;
    m.child = 1;
    return m;
}

std::array<uint8_t, 4> pixel(const icon::Pixmap& p, int x, int y) {
    size_t i = size_t((y * p.width + x) * 4);
    return {p.argb[i], p.argb[i + 1], p.argb[i + 2], p.argb[i + 3]};
}

}  // namespace

TEST(tray_colors_counts_and_summary) {
    CHECK(running(0, 0).color() == icon::GREEN);
    CHECK(running(0, 1).color() == icon::ORANGE);
    CHECK(running(1, 1).color() == icon::BLUE);
    CHECK_EQ(running(2, 1).viewers(), 3u);
    CHECK_EQ(running(2, 1).summary(), std::string("Running, 2 phones, 1 TV"));
    CHECK_EQ(running(0, 0).summary(), std::string("Running, nobody connected"));
    auto m = running(0, 0);
    m.run = {Run::Failed, false, "exit code 1"};
    CHECK(m.color() == icon::RED);
    CHECK(!m.is_up());
}

TEST(tray_icon_colors_and_badge) {
    auto p = icon::render(32, icon::GREEN, 0);
    CHECK_EQ(p.argb.size(), size_t(32 * 32 * 4));
    CHECK_EQ(int(pixel(p, 0, 0)[0]), 0);  // corner transparent
    CHECK((pixel(p, 8, 12) == std::array<uint8_t, 4>{255, icon::GREEN.r, icon::GREEN.g, icon::GREEN.b}));
    auto b = icon::render(64, icon::BLUE, 3);
    // The badge center area is white or ink, never the state color.
    auto c = pixel(b, int(0.735 * 64.0), int(0.265 * 64.0) - 7);
    CHECK((c == std::array<uint8_t, 4>{255, 0xff, 0xff, 0xff} || c == std::array<uint8_t, 4>{255, icon::INK.r, icon::INK.g, icon::INK.b}));
    CHECK_EQ(icon::render_all(icon::RED, 12).size(), icon::SIZES.size());
}

TEST(tray_strips_colors) {
    CHECK_EQ(strip_ansi("\x1b[2m2026\x1b[0m \x1b[32m INFO\x1b[0m hi"), std::string("2026  INFO hi"));
}

// Writes the icons as PPM files to look at: build/tests manual_dump_icons
TEST(manual_dump_icons) {
    std::filesystem::path dir = "/tmp/localdesk-icons";
    std::filesystem::create_directories(dir);
    struct {
        const char* name;
        icon::Rgb color;
        uint32_t badge;
    } icons[] = {{"stopped", icon::GREY, 0}, {"starting", icon::YELLOW, 0}, {"idle", icon::GREEN, 0}, {"phone", icon::BLUE, 1},
                 {"tv", icon::ORANGE, 2},    {"many", icon::BLUE, 12},      {"failed", icon::RED, 0}};
    for (auto& i : icons) {
        auto p = icon::render(64, i.color, i.badge);
        // Over a dark panel color, like GNOME's top bar.
        std::ofstream f(dir / (std::string(i.name) + ".ppm"), std::ios::binary);
        f << "P6 64 64 255\n";
        for (size_t k = 0; k < p.argb.size(); k += 4) {
            float a = p.argb[k] / 255.0f;
            for (int c = 1; c <= 3; c++) f.put(char(uint8_t(p.argb[k + c] * a + 0x1d * (1.0f - a))));
        }
    }
    printf("%s\n", dir.c_str());
}

TEST(tray_settings_load_save_and_args) {
    auto dir = std::filesystem::temp_directory_path() / std::format("ld-tray-{}", getpid());
    auto path = dir / "tray.conf";
    std::filesystem::remove_all(dir);
    CHECK(Settings::load(path) == Settings{});  // no file: defaults
    Settings s{"x264", 8'000'000};
    s.save(path);
    CHECK(Settings::load(path) == s);
    CHECK((s.args() == std::vector<std::string>{"--encoder", "x264", "--bitrate", "8000000"}));
    {
        std::ofstream out(path);
        out << "encoder=quicksync\nbitrate=12abc\nother=1\n";
    }
    CHECK(Settings::load(path) == Settings{});  // bad values: defaults
    std::filesystem::remove_all(dir);
}

TEST(tray_snapshot_carries_encoders) {
    ld::status::Snapshot s;
    s.version = 1;
    s.encoder = "x264";
    s.encoders = {{"nvenc", "no NVIDIA driver"}, {"vaapi", "no VAAPI device"}, {"x264", ""}};
    auto back = ld::status::Snapshot::from_json(s.to_json());
    REQUIRE(back.has_value());
    CHECK(*back == s);
    // Older servers send neither field.
    auto old = ld::status::Snapshot::from_json(R"({"version":1,"pid":2,"started":3})");
    REQUIRE(old.has_value());
    CHECK(!old->encoder && old->encoders.empty());
}
