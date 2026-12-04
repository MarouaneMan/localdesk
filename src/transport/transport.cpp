#include "transport/transport.h"

#include "transport/ws.h"
#include "transport/wt.h"

namespace ld::transport {

Server::Server(uint16_t port, const std::filesystem::path& cert, const std::filesystem::path& key)
    : pending_(std::make_shared<Channel<std::unique_ptr<Pending>>>()) {
    wt_ = std::make_unique<WtServer>(port, cert, key, pending_);
    ws_ = std::make_unique<WsListener>(port, cert, key, pending_);
}

Server::~Server() { shutdown(); }

std::unique_ptr<Pending> Server::try_accept() {
    auto p = pending_->try_pop();
    return p ? std::move(*p) : nullptr;
}

void Server::set_wakeup(std::shared_ptr<Wakeup> w) { pending_->set_wakeup(std::move(w)); }

void Server::shutdown() {
    ws_.reset();
    wt_.reset();
    pending_->close();
}

}  // namespace ld::transport
