#include "tray/supervisor.h"

#include <gio/gunixsocketaddress.h>
#include <signal.h>
#include <unistd.h>

#include <format>
#include <utility>
#include <vector>

namespace ld::tray {
namespace {

// After `stop`, the server gets this long to close its sessions and the portal before it's
// killed.
constexpr guint STOP_GRACE_S = 10;

}  // namespace

Supervisor::Supervisor(Hub& hub) : hub_(hub), cancel_(g_cancellable_new()) { follow_status(); }

Supervisor::~Supervisor() {
    g_cancellable_cancel(cancel_);
    g_object_unref(cancel_);
    if (kill_timer_) g_source_remove(kill_timer_);
    if (retry_timer_) g_source_remove(retry_timer_);
    if (child_) g_object_unref(child_);
}

std::filesystem::path Supervisor::server_binary() {
    std::error_code ec;
    auto exe = std::filesystem::read_symlink("/proc/self/exe", ec);
    if (!ec) {
        auto p = exe.parent_path() / "localdesk";
        if (std::filesystem::exists(p)) return p;
    }
    return "localdesk";
}

void Supervisor::handle(Cmd cmd) {
    switch (cmd) {
        case Cmd::Start:
            if (!child_ && !hub_.model.is_up()) {
                start();
                stopping_ = false;
            }
            break;
        case Cmd::Stop:
            restart_ = false;
            if (stop()) stopping_ = true;
            break;
        case Cmd::Restart:
            if (child_ && stop()) {
                stopping_ = true;
                restart_ = true;
            }
            break;
        case Cmd::Quit:
            quitting_ = true;
            if (child_ && stop()) {
                stopping_ = true;
            } else if (hub_.quit) {
                hub_.quit();
            }
            break;
    }
}

void Supervisor::start() {
    hub_.rotate_log();
    auto bin = server_binary();
    GSubprocessLauncher* l = g_subprocess_launcher_new(
        GSubprocessFlags(G_SUBPROCESS_FLAGS_STDOUT_PIPE | G_SUBPROCESS_FLAGS_STDERR_PIPE));
    g_subprocess_launcher_setenv(l, "NO_COLOR", "1", TRUE);  // plain log lines
    GError* err = nullptr;
    std::vector<std::string> args{bin.string()};
    for (auto& a : hub_.model.settings.args()) args.push_back(a);
    std::string line;
    for (auto& a : args) line += (line.empty() ? "" : " ") + a;
    hub_.note("running " + line);
    std::vector<const char*> argv;
    for (auto& a : args) argv.push_back(a.c_str());
    argv.push_back(nullptr);
    last_error_.clear();
    GSubprocess* p = g_subprocess_launcher_spawnv(l, argv.data(), &err);
    g_object_unref(l);
    if (!p) {
        std::string e = err ? err->message : "?";
        g_clear_error(&err);
        hub_.note(std::format("can't start {}: {}", bin.string(), e));
        hub_.update([&](Model& m) { m.run = {Run::Failed, false, "can't start localdesk: " + e}; });
        return;
    }
    child_ = p;
    for (GInputStream* s : {g_subprocess_get_stdout_pipe(p), g_subprocess_get_stderr_pipe(p)}) {
        read_lines(g_data_input_stream_new(s));
    }
    g_subprocess_wait_async(
        p, cancel_,
        [](GObject* src, GAsyncResult* res, gpointer data) {
            GError* e = nullptr;
            if (!g_subprocess_wait_finish(G_SUBPROCESS(src), res, &e)) {
                bool cancelled = g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED);
                g_clear_error(&e);
                if (cancelled) return;
            }
            static_cast<Supervisor*>(data)->exited(G_SUBPROCESS(src));
        },
        this);
    const char* id = g_subprocess_get_identifier(p);
    uint32_t pid = id ? uint32_t(std::stoul(id)) : 0;
    hub_.update([&](Model& m) {
        m.child = pid;
        m.run = {Run::Starting};
    });
}

void Supervisor::exited(GSubprocess* p) {
    if (kill_timer_) {
        g_source_remove(kill_timer_);
        kill_timer_ = 0;
    }
    Run run;
    std::string how;
    bool ok = false;
    if (g_subprocess_get_if_exited(p)) {
        int code = g_subprocess_get_exit_status(p);
        how = std::format("exit status: {}", code);
        ok = code == 0;
        if (!ok && !stopping_) {
            run = {Run::Failed, false, last_error_.empty() ? std::format("exit code {}, see the log", code) : last_error_};
        }
    } else {
        int sig = g_subprocess_get_term_sig(p);
        how = std::format("signal: {} ({})", sig, strsignal(sig));
        if (!stopping_) run = {Run::Failed, false, how + ", see the log"};
    }
    hub_.note(std::format("localdesk {} ({})", ok || stopping_ ? "exited" : "failed", how));
    if (child_ == p) {
        g_object_unref(child_);
        child_ = nullptr;
    }
    hub_.update([&](Model& m) {
        m.child.reset();
        m.run = run;
    });
    if (quitting_ && hub_.quit) return hub_.quit();
    if (std::exchange(restart_, false)) {
        stopping_ = false;
        start();
    }
}

void Supervisor::read_lines(GDataInputStream* in) {
    g_data_input_stream_read_line_async(
        in, G_PRIORITY_DEFAULT, cancel_,
        [](GObject* src, GAsyncResult* res, gpointer data) {
            auto* in = G_DATA_INPUT_STREAM(src);
            GError* e = nullptr;
            gsize len = 0;
            char* line = g_data_input_stream_read_line_finish_utf8(in, res, &len, &e);
            if (!line) {
                g_clear_error(&e);
                g_object_unref(in);
                return;  // EOF, error or shutting down
            }
            auto* sup = static_cast<Supervisor*>(data);
            std::string text = strip_ansi(line);
            // "<time> ERROR <target>: <message>": keep the message's first line.
            if (auto at = text.find(" ERROR "); at != std::string::npos) {
                auto colon = text.find(": ", at);
                sup->last_error_ = colon == std::string::npos ? text.substr(at + 7) : text.substr(colon + 2);
            }
            sup->hub_.log(text);
            g_free(line);
            sup->read_lines(in);
        },
        this);
}

bool Supervisor::stop() {
    bool sent = false;
    GSocketClient* client = g_socket_client_new();
    GSocketAddress* addr = g_unix_socket_address_new(status::socket_path().c_str());
    GSocketConnection* conn = g_socket_client_connect(client, G_SOCKET_CONNECTABLE(addr), nullptr, nullptr);
    g_object_unref(addr);
    g_object_unref(client);
    if (conn) {
        GOutputStream* out = g_io_stream_get_output_stream(G_IO_STREAM(conn));
        sent = g_output_stream_write_all(out, "stop\n", 5, nullptr, nullptr, nullptr);
        // Stay connected a moment instead of hanging up before the server read the command.
        g_timeout_add_seconds(2, [](gpointer c) {
            g_object_unref(c);
            return G_SOURCE_REMOVE;
        }, conn);
    }
    if (sent) {
        hub_.note("asked localdesk to stop");
    } else if (child_) {
        hub_.note("sending SIGINT to localdesk");
        g_subprocess_send_signal(child_, SIGINT);
    } else {
        return false;
    }
    if (child_ && !kill_timer_) {
        kill_timer_ = g_timeout_add_seconds(STOP_GRACE_S, [](gpointer data) {
            auto* sup = static_cast<Supervisor*>(data);
            sup->kill_timer_ = 0;
            if (sup->child_) {
                sup->hub_.note(std::format("localdesk still running {} s after stop; killing it", STOP_GRACE_S));
                g_subprocess_force_exit(sup->child_);
            }
            return G_SOURCE_REMOVE;
        }, this);
    }
    hub_.update([](Model& m) { m.run = {Run::Stopping}; });
    return true;
}

// Keeps a connection to the status socket, retrying every second, and mirrors the snapshots
// into the model.
void Supervisor::follow_status() {
    GSocketClient* client = g_socket_client_new();
    GSocketAddress* addr = g_unix_socket_address_new(status::socket_path().c_str());
    g_socket_client_connect_async(
        client, G_SOCKET_CONNECTABLE(addr), cancel_,
        [](GObject* src, GAsyncResult* res, gpointer data) {
            GError* e = nullptr;
            GSocketConnection* conn = g_socket_client_connect_finish(G_SOCKET_CLIENT(src), res, &e);
            g_object_unref(src);
            if (!conn) {
                bool cancelled = g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED);
                g_clear_error(&e);
                if (cancelled) return;
                static_cast<Supervisor*>(data)->retry_status();
                return;
            }
            GDataInputStream* in = g_data_input_stream_new(g_io_stream_get_input_stream(G_IO_STREAM(conn)));
            // The stream keeps a ref on its base stream, not on the connection: tie them.
            g_object_set_data_full(G_OBJECT(in), "conn", conn, g_object_unref);
            static_cast<Supervisor*>(data)->read_status(in);
        },
        this);
    g_object_unref(addr);
}

void Supervisor::read_status(GDataInputStream* in) {
    g_data_input_stream_read_line_async(
        in, G_PRIORITY_DEFAULT, cancel_,
        [](GObject* src, GAsyncResult* res, gpointer data) {
            auto* in = G_DATA_INPUT_STREAM(src);
            GError* e = nullptr;
            char* line = g_data_input_stream_read_line_finish_utf8(in, res, nullptr, &e);
            auto* sup = static_cast<Supervisor*>(data);
            if (!line) {
                bool cancelled = e && g_error_matches(e, G_IO_ERROR, G_IO_ERROR_CANCELLED);
                g_clear_error(&e);
                g_object_unref(in);
                if (cancelled) return;
                sup->status_gone();
                sup->retry_status();
                return;
            }
            if (auto snap = status::Snapshot::from_json(line)) {
                sup->hub_.update([&](Model& m) {
                    bool ours = m.child && *m.child == snap->pid;
                    if (m.run.kind != Run::Stopping) m.run = {Run::Running, ours};
                    if (!snap->encoders.empty()) m.encoders = snap->encoders;
                    m.status = std::move(*snap);
                });
            }
            g_free(line);
            sup->read_status(in);
        },
        this);
}

void Supervisor::retry_status() {
    if (retry_timer_) return;
    retry_timer_ = g_timeout_add_seconds(1, [](gpointer d) {
        auto* sup = static_cast<Supervisor*>(d);
        sup->retry_timer_ = 0;
        sup->follow_status();
        return G_SOURCE_REMOVE;
    }, this);
}

// Gone: our child's exit is handled by exited(); an outside server just disappears.
void Supervisor::status_gone() {
    hub_.update([](Model& m) {
        m.status.reset();
        if (!m.child && (m.run.kind == Run::Running || m.run.kind == Run::Stopping)) m.run = {Run::Stopped};
    });
}

}  // namespace ld::tray
