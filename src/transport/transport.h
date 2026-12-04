// The stream server: WebTransport (UDP) and WebSocket over TLS (TCP) on the same port. Frames
// go out, control messages come in; Session hides which transport a client uses.
//
// WebTransport sends each frame on its own unidirectional stream. Streams are opened in frame
// order and older frames are written first, so when bandwidth is short bytes go out in frame
// order (a big keyframe goes out before the small frames after it, which can't be decoded
// without it anyway). A lost packet still only delays its own frame, so the client may
// sometimes get frames out of order and has to sort that out.
//
// The client sends control messages (keyframe requests, clicks) on one bidirectional stream
// that it opens (WebSocket: binary messages).
//
// WebSocket exists for iOS WebKit, whose WebTransport freezes after ~16 MiB.
#pragma once

#include <chrono>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>

#include "common/sync.h"
#include "common/util.h"
#include "proto/proto.h"

namespace ld::transport {

// A client that grants no new stream (WebTransport) or doesn't take a frame (WebSocket) for
// this long has stopped reading (e.g. a locked phone that still answers keep-alives): the
// session ends. Shorter pauses (a Wi-Fi hiccup) only skip frames.
inline constexpr auto STALLED = std::chrono::seconds(10);

using Controls = std::shared_ptr<Channel<proto::ControlMsg>>;

class Session {
public:
    virtual ~Session() = default;
    SockAddr remote() const { return remote_; }
    // "WebTransport" or "WebSocket".
    virtual const char* kind() const = 0;
    // Control messages from the client. Closed when the control stream or the connection ends.
    // (QUIC only announces a stream once data is sent on it, so nothing shows up here until the
    // client's first message.)
    virtual Controls controls() = 0;
    // Queues one frame. WebTransport: opens a new stream for it and returns once it's open (so
    // frames keep their order), not when it's sent. WebSocket: queues it as one message.
    // `hold` delays the write (testing late frames). Throws when the connection is gone or the
    // client stopped reading for STALLED.
    virtual void send_frame(const proto::FrameHeader& header, const Bytes& payload, Clock::duration hold) = 0;
    // True while the last frame is still on its way out. The send loop then encodes nothing:
    // the next frame it sends is the newest picture, never a backlog. WebSocket: until the
    // frame is written and the kernel has little of it left unsent. WebTransport: never (each
    // frame has its own stream and QUIC flow control).
    virtual bool busy() const { return false; }
    // `w` is poked when busy() turns false (or the connection ends).
    virtual void set_ready_wakeup(std::shared_ptr<Wakeup>) {}

protected:
    SockAddr remote_;
};

// A client that connected; establish() does the rest of the handshake (TLS + WebSocket
// upgrade). WebTransport sessions arrive already established.
class Pending {
public:
    virtual ~Pending() = default;
    virtual std::unique_ptr<Session> establish() = 0;
};

class WtServer;
class WsListener;

class Server {
public:
    // Listens on UDP `port` (WebTransport) and TCP `port` (WebSocket), IPv4 and IPv6, with
    // the given PEM certificate and key.
    Server(uint16_t port, const std::filesystem::path& cert, const std::filesystem::path& key);
    ~Server();

    // The next client, or nullptr once shut down. Wakes `wake` when one arrives.
    std::unique_ptr<Pending> try_accept();
    void set_wakeup(std::shared_ptr<Wakeup> w);
    void shutdown();

private:
    std::shared_ptr<Channel<std::unique_ptr<Pending>>> pending_;
    std::unique_ptr<WtServer> wt_;
    std::unique_ptr<WsListener> ws_;
};

}  // namespace ld::transport
