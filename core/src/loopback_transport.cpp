// In-memory transport for tests. Delivery is immediate on the next poll().
#include <deque>
#include <string>
#include <unordered_map>

#include "wp/transport.h"

namespace wp {

class LoopbackEndpoint;

class LoopbackHub {
public:
    LoopbackEndpoint* listener = nullptr;
    ConnId nextConn = 1;
    int dropEvery = 0;
    std::uint64_t unreliableSeq = 0;
};

class LoopbackEndpoint final : public ITransport {
public:
    explicit LoopbackEndpoint(std::shared_ptr<LoopbackHub> hub) : hub_(std::move(hub)) {}

    ~LoopbackEndpoint() override {
        for (auto& [conn, peer] : peers_) peer->onPeerGone(conn);
        if (hub_->listener == this) hub_->listener = nullptr;
    }

    bool listen(std::uint16_t) override {
        if (hub_->listener) return false;
        hub_->listener = this;
        return true;
    }

    ConnId connect(const std::string&) override {
        LoopbackEndpoint* host = hub_->listener;
        if (!host || host == this) return 0;
        const ConnId c = hub_->nextConn++;
        peers_[c] = host;
        host->peers_[c] = this;
        inbox_.push_back({TransportEvent::Type::Connected, c, {}});
        host->inbox_.push_back({TransportEvent::Type::Connected, c, {}});
        return c;
    }

    bool send(ConnId conn, const std::vector<std::uint8_t>& bytes, Channel ch) override {
        auto it = peers_.find(conn);
        if (it == peers_.end()) return false;
        if (ch == Channel::Unreliable) {
            const auto seq = ++hub_->unreliableSeq;
            if (hub_->dropEvery > 0 && seq % hub_->dropEvery == 0) return true;  // "lost"
        }
        it->second->inbox_.push_back({TransportEvent::Type::Data, conn, bytes});
        return true;
    }

    void disconnect(ConnId conn) override {
        auto it = peers_.find(conn);
        if (it == peers_.end()) return;
        it->second->onPeerGone(conn);
        peers_.erase(it);
        inbox_.push_back({TransportEvent::Type::Disconnected, conn, {}});
    }

    bool poll(TransportEvent& out) override {
        if (inbox_.empty()) return false;
        out = std::move(inbox_.front());
        inbox_.pop_front();
        return true;
    }

    std::string peerAddress(ConnId conn, std::uint16_t) override {
        return peers_.count(conn) ? "loop:" + std::to_string(conn) : std::string();
    }

    void onPeerGone(ConnId conn) {
        if (peers_.erase(conn)) inbox_.push_back({TransportEvent::Type::Disconnected, conn, {}});
    }

private:
    std::shared_ptr<LoopbackHub> hub_;
    std::unordered_map<ConnId, LoopbackEndpoint*> peers_;
    std::deque<TransportEvent> inbox_;
};

std::shared_ptr<LoopbackHub> makeLoopbackHub() { return std::make_shared<LoopbackHub>(); }

std::unique_ptr<ITransport> makeLoopbackTransport(std::shared_ptr<LoopbackHub> hub) {
    return std::make_unique<LoopbackEndpoint>(std::move(hub));
}

void setLoopbackUnreliableDrop(LoopbackHub& hub, int n) { hub.dropEvery = n; }

}  // namespace wp
