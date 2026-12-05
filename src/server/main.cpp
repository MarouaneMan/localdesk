// LocalDesk streaming server.
//
// Threads: the main thread accepts clients and waits for shutdown (Ctrl+C, SIGTERM or `stop`
// on the status socket); each client gets a thread that runs its send loop; the transports,
// the page server, the status socket, the capture and the TV stream have their own.

#include <signal.h>

#include <CLI/CLI.hpp>
#include <atomic>
#include <format>
#include <list>

#include "capture/capture.h"
#include "common/log.h"
#include "server/hls_server.h"
#include "server/source.h"
#include "server/status.h"
#include "server/web.h"
#include "transport/tls.h"
#include "transport/transport.h"

using namespace ld;

namespace {

constexpr const char* TARGET = "localdesk";

struct Args {
    uint16_t port = 4433;
    uint16_t web_port = 8443;
    std::string cert = (config_dir() / "server.crt").string();
    std::string key = (config_dir() / "server.key").string();
    uint32_t fps = 60;
    std::string source = "screen";
    std::string file = "test-data/test.h264";
    uint32_t bitrate = 16'000'000;
    std::string size = "1920x1080";
    std::string encoder = "auto";
    bool view_only = false;
    uint16_t hls_port = 8080;
    uint32_t hls_fps = 60;
    uint32_t hls_cq = 23;
    uint32_t hls_max_bitrate = 10'000'000;
    uint32_t hls_audio_bitrate = 160'000;
    uint64_t chaos_delay_ms = 0;
    uint32_t chaos_every = 0;
};

// One client's thread.
struct SessionThread {
    std::atomic<bool> stop{false};
    std::atomic<bool> done{false};
    std::shared_ptr<Wakeup> wake = std::make_shared<Wakeup>();
    std::thread thread;
};

std::atomic<bool> g_signal{false};
// Set once the accept loop runs; before that (e.g. GNOME's share dialog is up) a signal just
// ends the process, as the default action would.
std::atomic<bool> g_serving{false};

}  // namespace

int main(int argc, char** argv) {
    log::init("info");
    Args a;
    CLI::App app{"LocalDesk streaming server"};
    app.add_option("--port", a.port, "UDP port for WebTransport (and TCP for WebSocket)")->capture_default_str();
    app.add_option("--web-port", a.web_port, "TCP port for the web page (HTTPS); 0 to not serve it (e.g. using `npm run dev`)")
        ->capture_default_str();
    app.add_option("--cert", a.cert, "Server certificate (PEM), made by scripts/make-cert.sh")->capture_default_str();
    app.add_option("--key", a.key, "Server key (PEM)")->capture_default_str();
    app.add_option("--fps", a.fps, "Frames per second for the file and fake sources (the screen sends at its own rate)")
        ->capture_default_str();
    app.add_option("--source", a.source, "fake: synthetic frames (not decodable); file: H.264 from --file, looped; screen: the live screen")
        ->check(CLI::IsMember({"fake", "file", "screen"}))
        ->capture_default_str();
    app.add_option("--file", a.file, "Annex B H.264 file for `--source file`")->capture_default_str();
    app.add_option("--bitrate", a.bitrate, "`--source screen`: CBR bitrate in bit/s")->capture_default_str();
    app.add_option("--size", a.size, "`--source screen`: frame size, or \"native\" for the screen's size (no scaling)")
        ->capture_default_str();
    app.add_option("--encoder", a.encoder,
                   "`--source screen`: H.264 encoder. auto: nvenc (NVIDIA) if it works, else x264 (CPU, through FFmpeg). "
                   "vaapi (Intel/AMD hardware, through FFmpeg) only when asked for")
        ->check(CLI::IsMember({"auto", "nvenc", "vaapi", "x264"}))
        ->capture_default_str();
    app.add_flag("--view-only", a.view_only, "`--source screen`: don't ask GNOME for pointer control; clients can't click");
    app.add_option("--hls-port", a.hls_port, "TCP port for the TV stream (HLS over plain HTTP, with audio); 0 to turn it off. Needs --source screen")
        ->capture_default_str();
    app.add_option("--hls-fps", a.hls_fps, "TV stream frame rate (50 suits 50 fps broadcasts)")->capture_default_str();
    app.add_option("--hls-cq", a.hls_cq, "TV stream quality target, 1-51, lower is better (NVENC cq, x264 crf, VAAPI quality)")->capture_default_str();
    app.add_option("--hls-max-bitrate", a.hls_max_bitrate, "TV stream bitrate cap in bit/s")->capture_default_str();
    app.add_option("--hls-audio-bitrate", a.hls_audio_bitrate, "TV stream AAC bitrate in bit/s")->capture_default_str();
    app.add_option("--chaos-delay-ms", a.chaos_delay_ms, "Testing: write every --chaos-every'th frame this many ms late")
        ->capture_default_str();
    app.add_option("--chaos-every", a.chaos_every)->capture_default_str();
    CLI11_PARSE(app, argc, argv);

    // Signals are taken by a thread of their own (sigwait), so block them everywhere first:
    // every thread started from here on inherits the mask.
    sigset_t sigs;
    sigemptyset(&sigs);
    sigaddset(&sigs, SIGINT);
    sigaddset(&sigs, SIGTERM);
    pthread_sigmask(SIG_BLOCK, &sigs, nullptr);
    signal(SIGPIPE, SIG_IGN);

    auto main_wake = std::make_shared<Wakeup>();
    std::unique_ptr<capture::Capture> capture;
    try {
        if (a.fps == 0) fail("--fps must be at least 1");
        if (a.hls_fps < 1 || a.hls_fps > 240) fail("--hls-fps must be 1 to 240");
        if (a.hls_cq < 1 || a.hls_cq > 51) fail("--hls-cq must be 1 to 51");
        auto size = capture::Size::parse(a.size);
        for (auto& path : {a.cert, a.key}) {
            if (!std::filesystem::exists(path)) {
                fail(path +
                     " not found: run make-cert.sh once (/usr/share/localdesk/make-cert.sh when installed from the .deb, "
                     "scripts/make-cert.sh in the repo), or pass --cert/--key");
            }
        }

        std::thread([sigs, main_wake] {
            int sig = 0;
            sigwait(&sigs, &sig);
            if (!g_serving) {
                log::info(TARGET, "{} while starting: exiting", sig == SIGINT ? "ctrl+c" : "SIGTERM");
                std::_Exit(128 + sig);
            }
            log::info(TARGET, "{}: shutting down (again to force)", sig == SIGINT ? "ctrl+c" : "SIGTERM");
            g_signal = true;
            main_wake->notify();
            // A second signal exits at once, in case the clean shutdown hangs.
            sigwait(&sigs, &sig);
            log::warn(TARGET, "second {}: exiting without cleaning up", sig == SIGINT ? "ctrl+c" : "SIGTERM");
            std::_Exit(128 + sig);
        }).detach();

        // First, so a second instance fails before the screen-share dialog.
        std::optional<std::string> page;
        if (a.web_port != 0) page = std::format("https://{}:{}", local_name(), a.web_port);
        auto status = std::make_shared<server::Status>(page, std::nullopt);
        status->bind(status::socket_path());
        status->set_stop_wakeup(main_wake);

        std::shared_ptr<const server::Clip> clip;
        if (a.source == "file") clip = server::Clip::load(a.file);
        if (a.source == "screen") {
            // Before the share dialog, and with every setting used later, so a missing driver or
            // library shows now and not on the first client.
            std::vector<video::EncoderConfig> configs{video::EncoderConfig::low_latency(a.bitrate)};
            if (a.hls_port != 0) configs.push_back(video::EncoderConfig::quality(a.hls_cq, a.hls_max_bitrate, a.hls_fps));
            auto choice = video::choose(video::parse_backend(a.encoder), configs);
            auto backend = choice.backend;
            std::vector<status::EncoderInfo> encoders;
            for (auto& p : choice.probes) encoders.push_back({video::name(p.backend), p.error});
            status->set_encoders(video::name(backend), std::move(encoders));
            capture = capture::Capture::start({false, size, !a.view_only, backend});
            log::info(TARGET, "screen capture started: {}, {} bit/s, {}", size.to_string(), a.bitrate, video::name(backend));
        }
        server::Options opts;
        if (capture) opts.input = capture->input();
        opts.chaos_every = a.chaos_delay_ms > 0 ? a.chaos_every : 0;
        opts.chaos_delay = std::chrono::milliseconds(a.chaos_delay_ms);
        if (opts.chaos_every > 0) log::info(TARGET, "chaos: every {}th frame written {} ms late", opts.chaos_every, a.chaos_delay_ms);

        transport::Server server(a.port, a.cert, a.key);
        server.set_wakeup(main_wake);
        std::unique_ptr<server::WebServer> web;
        if (a.web_port != 0) {
            web = std::make_unique<server::WebServer>(a.web_port, tls::server_ctx(a.cert, a.key),
                                                      std::make_shared<server::Site>(a.port));
            log::info(TARGET, "open https://{}:{}", local_name(), a.web_port);
        }

        std::shared_ptr<server::Hls> tv;
        if (a.hls_port != 0 && !capture) {
            log::info(TARGET, "TV stream off: it needs --source screen");
        } else if (a.hls_port != 0) {
            tv = std::make_shared<server::Hls>(
                capture->slots(), capture->frames(), status, server::HlsConfig{a.hls_port, a.hls_fps, a.hls_cq, a.hls_max_bitrate, a.hls_audio_bitrate});
            tv->bind();
            log::info(TARGET, "TV: {} (starts when a player opens it)", tv->url());
            status->set_tv(tv->url());
        }

        std::list<SessionThread> sessions;
        g_serving = true;
        for (;;) {
            if (g_signal) break;
            if (status->stop_requested()) {
                log::info(TARGET, "shutting down (asked over the status socket)");
                break;
            }
            // Reap finished sessions.
            for (auto it = sessions.begin(); it != sessions.end();) {
                if (it->done) {
                    it->thread.join();
                    it = sessions.erase(it);
                } else {
                    ++it;
                }
            }
            auto pending = server.try_accept();
            if (!pending) {
                main_wake->wait_until(Clock::now() + std::chrono::seconds(1));
                continue;
            }
            auto& st = sessions.emplace_back();
            auto* s = &st;
            std::optional<std::pair<video::Slots, capture::Frames>> screen;
            if (capture) screen = {{capture->slots(), capture->frames()}};
            st.thread = std::thread([s, pending = std::move(pending), clip, screen, &opts, &a, status, main_wake]() mutable {
                pthread_setname_np(pthread_self(), "session");
                Defer done{[&] {
                    s->done = true;
                    main_wake->notify();
                }};
                std::unique_ptr<transport::Session> session;
                try {
                    session = pending->establish();
                } catch (const std::exception& e) {
                    return log::info(TARGET, "handshake failed: {}", e.what());
                }
                auto remote = session->remote().to_string();
                log::info(TARGET, "session started remote={} transport={}", remote, session->kind());
                auto listed = status->session(session->remote().ip(), session->kind());
                try {
                    std::unique_ptr<server::Source> source;
                    if (clip) source = server::file_source(clip, a.fps);
                    else if (screen) source = server::screen_source(screen->first, screen->second, a.bitrate);
                    else source = server::fake_source(a.fps);
                    server::stream_session(*session, *source, opts, s->stop, s->wake);
                    log::info(TARGET, "session ended remote={}", remote);
                } catch (const std::exception& e) {
                    log::error(TARGET, "session ended remote={}: {}", remote, e.what());
                }
            });
        }

        // Stop the TV stream and the capture first (removes GNOME's sharing indicator), then end
        // the sessions, which closes their encoders.
        if (tv) tv->shutdown();
        if (capture) {
            capture->stop();
            capture.reset();
            log::info(TARGET, "screen capture stopped");
        }
        for (auto& s : sessions) {
            s.stop = true;
            s.wake->notify();
        }
        server.shutdown();
        for (auto& s : sessions) s.thread.join();
        return 0;
    } catch (const std::exception& e) {
        log::error(TARGET, "{}", e.what());
        if (capture) {
            try {
                capture->stop();
            } catch (...) {
            }
        }
        return 1;
    }
}
