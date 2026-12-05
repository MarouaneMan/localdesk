// Runs `localdesk` as a child (its output goes to the log), stops it, and follows its status
// socket. A server started elsewhere (a terminal) shows up through the socket too, and can be
// stopped from the tray, but its logs stay in its terminal. All on the GLib main loop.
#pragma once

#include <gio/gio.h>

#include <filesystem>
#include <string>

#include "tray/hub.h"

namespace ld::tray {

class Supervisor {
public:
    explicit Supervisor(Hub& hub);
    ~Supervisor();
    void handle(Cmd cmd);

    // `localdesk` next to this binary, else from PATH.
    static std::filesystem::path server_binary();

private:
    void start();
    // Asks the server to stop: over the status socket when it answers (clean: sessions and the
    // portal close), else SIGINT to our child (same path as Ctrl+C). False if nothing to stop.
    bool stop();
    void exited(GSubprocess* p);
    void read_lines(GDataInputStream* in);
    void follow_status();
    void read_status(GDataInputStream* in);
    void status_gone();
    // Connects to the status socket again in a second.
    void retry_status();

    Hub& hub_;
    GSubprocess* child_ = nullptr;
    GCancellable* cancel_ = nullptr;
    bool stopping_ = false;
    bool quitting_ = false;
    bool restart_ = false;  // start again once our child exits
    // Our child's last ERROR line (its message), for the failure shown in the menu.
    std::string last_error_;
    guint kill_timer_ = 0;
    guint retry_timer_ = 0;
};

}  // namespace ld::tray
