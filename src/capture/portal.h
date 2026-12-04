// GNOME portal session: one monitor, cursor embedded, restore token on disk.
//
// With input (the default for the server), the session is a RemoteDesktop session that also
// carries the screen cast, so GNOME asks once for both and Input can click. Without input it's
// a plain ScreenCast session. The two keep separate restore tokens.
//
// D-Bus through GIO: requests are answered by a Response signal on a request object, which is
// waited for on a private main context.
#pragma once

#include <memory>
#include <optional>
#include <string>
#include <thread>

#include "common/sync.h"

typedef struct _GDBusConnection GDBusConnection;

namespace ld::capture {

// Mouse button for Input::click.
enum class Button { Left, Right };

struct Remote;

// Pointer input into the shared monitor. Cheap to copy. Events go to one worker thread that
// applies them in order; of several queued moves only the newest is applied.
class Input {
public:
    explicit Input(std::shared_ptr<Remote> r) : remote_(std::move(r)) {}
    // Moves the pointer to (x, y) of the monitor, each from 0 to 1.
    void move_to(double x, double y) const;
    // Moves the pointer to (x, y) and clicks.
    void click(Button button, double x, double y) const;

private:
    std::shared_ptr<Remote> remote_;
};

class Portal {
public:
    // input: also ask for pointer control (RemoteDesktop portal).
    static std::unique_ptr<Portal> open(bool input);
    ~Portal();

    uint32_t node_id() const { return node_id_; }
    // Pointer input, if this is a RemoteDesktop session.
    std::optional<Input> input() const;
    // The PipeWire remote for the session's stream (an fd the caller owns).
    int pipewire_fd();
    // Ends the session, which removes GNOME's screen-share indicator.
    void close();

private:
    Portal() = default;

    GDBusConnection* bus_ = nullptr;
    std::string session_;
    uint32_t node_id_ = 0;
    std::shared_ptr<Remote> remote_;
    bool closed_ = false;
};

}  // namespace ld::capture
