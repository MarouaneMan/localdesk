#pragma once

#include <memory>

#include "transport/transport.h"

namespace ld::transport {

// WebTransport over HTTP/3 on ngtcp2 (QUIC) + OpenSSL, one thread for every connection.
//
// Only what the web client needs: the extended CONNECT that opens a session (draft-02 and
// later, the settings Chrome and Firefox ask for), server-opened unidirectional streams (one
// per frame) and the client's bidirectional control stream. No datagrams, no server-opened
// bidirectional streams, one session per connection.
class WtServer {
public:
    struct Core;

    WtServer(uint16_t port, const std::filesystem::path& cert, const std::filesystem::path& key,
             std::shared_ptr<Channel<std::unique_ptr<Pending>>> out);
    ~WtServer();

private:
    std::shared_ptr<Core> core_;
};

}  // namespace ld::transport
