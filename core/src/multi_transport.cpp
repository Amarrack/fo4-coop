#include <map>
#include <utility>

#include "wp/transport.h"

namespace wp {
namespace {

class MultiTransport final : public ITransport {
public:
    explicit MultiTransport(std::vector<TransportRoute> routes) : routes_(std::move(routes)) {}

    bool listen(std::uint16_t port) override {
        bool any = false;
        for (auto& r : routes_) any = r.transport->listen(port) || any;
        return any;
    }

    ConnId connect(const std::string& address) override {
        if (routes_.empty()) return 0;
        std::size_t index = routes_.size() - 1;
        for (std::size_t i = 0; i < routes_.size(); ++i)
            if (!routes_[i].prefix.empty() && address.starts_with(routes_[i].prefix)) {
                index = i;
                break;
            }
        const ConnId inner = routes_[index].transport->connect(address);
        return inner ? outerFor(index, inner) : 0;
    }

    bool send(ConnId conn, const std::vector<std::uint8_t>& bytes, Channel ch) override {
        const auto it = outer_.find(conn);
        return it != outer_.end() && routes_[it->second.first].transport->send(it->second.second, bytes, ch);
    }

    void disconnect(ConnId conn) override {
        const auto it = outer_.find(conn);
        if (it == outer_.end()) return;
        routes_[it->second.first].transport->disconnect(it->second.second);
    }

    std::string peerAddress(ConnId conn, std::uint16_t listenPort) override {
        const auto it = outer_.find(conn);
        if (it == outer_.end()) return {};
        return routes_[it->second.first].transport->peerAddress(it->second.second, listenPort);
    }

    bool poll(TransportEvent& out) override {
        // Round-robin, so one busy transport can't starve the others.
        for (std::size_t n = 0; n < routes_.size(); ++n) {
            const std::size_t i = (next_ + n) % routes_.size();
            TransportEvent ev;
            if (!routes_[i].transport->poll(ev)) continue;
            next_ = (i + 1) % routes_.size();
            const ConnId inner = ev.conn;
            out = std::move(ev);
            out.conn = outerFor(i, inner);
            if (out.type == TransportEvent::Type::Disconnected) forget(i, inner);
            return true;
        }
        return false;
    }

private:
    ConnId outerFor(std::size_t index, ConnId inner) {
        const auto key = std::make_pair(index, inner);
        if (const auto it = inner_.find(key); it != inner_.end()) return it->second;
        const ConnId id = nextId_++;
        inner_[key] = id;
        outer_[id] = key;
        return id;
    }

    void forget(std::size_t index, ConnId inner) {
        const auto key = std::make_pair(index, inner);
        if (const auto it = inner_.find(key); it != inner_.end()) {
            outer_.erase(it->second);
            inner_.erase(it);
        }
    }

    std::vector<TransportRoute> routes_;
    std::map<std::pair<std::size_t, ConnId>, ConnId> inner_;
    std::map<ConnId, std::pair<std::size_t, ConnId>> outer_;
    ConnId nextId_ = 1;
    std::size_t next_ = 0;
};

}  // namespace

std::unique_ptr<ITransport> makeMultiTransport(std::vector<TransportRoute> routes) {
    return std::make_unique<MultiTransport>(std::move(routes));
}

}  // namespace wp
