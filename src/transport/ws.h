#pragma once

#include <fcntl.h>

#include <thread>

#include "transport/tls.h"
#include "transport/transport.h"

namespace ld::transport {

// Accepts TCP connections on [::]:port and hands them out as Pending (the handshakes run in
// establish(), on the caller's thread).
class WsListener {
public:
    WsListener(uint16_t port, const std::filesystem::path& cert, const std::filesystem::path& key,
               std::shared_ptr<Channel<std::unique_ptr<Pending>>> out);
    ~WsListener();

private:
    void run();

    tls::Ctx ctx_;
    std::shared_ptr<Channel<std::unique_ptr<Pending>>> out_;
    int fd_ = -1, stop_ = -1;
    std::thread thread_;
};

}  // namespace ld::transport
