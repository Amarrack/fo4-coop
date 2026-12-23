// ENet transport: the direct-IP / LAN path and what the headless bot uses.
// The Steam Networking Sockets transport (plugin only) implements the same interface.
#include <enet/enet.h>

#include <atomic>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <string>
#include <unordered_map>

#include "wp/transport.h"

namespace wp {
namespace {

std::once_flag gEnetInit;

constexpr std::size_t kMaxPeers = kMaxPlayers + 4;  // a few spare slots to send Reject
constexpr std::size_t kChannels = 2;

class EnetTransport final : public ITransport {
public:
    EnetTransport() {
        std::call_once(gEnetInit, [] {
            enet_initialize();
            std::atexit(enet_deinitialize);
        });
    }

    ~EnetTransport() override {
        if (host_) {
            for (auto& [id, peer] : peers_) enet_peer_disconnect_now(peer, 0);
            enet_host_destroy(host_);
        }
    }

    bool listen(std::uint16_t port) override {
        if (host_) return false;
        ENetAddress addr{};
        addr.host = ENET_HOST_ANY;
        addr.port = port;
        host_ = enet_host_create(&addr, kMaxPeers, kChannels, 0, 0);
        return host_ != nullptr;
    }

    ConnId connect(const std::string& address) override {
        // A few peers, not one: after a lost connection the next try may start while the
        // old peer is still closing.
        if (!host_) host_ = enet_host_create(nullptr, 4, kChannels, 0, 0);
        if (!host_) return 0;
        const auto colon = address.rfind(':');
        if (colon == std::string::npos) return 0;
        ENetAddress addr{};
        if (enet_address_set_host(&addr, address.substr(0, colon).c_str()) != 0) return 0;
        addr.port = static_cast<enet_uint16>(std::atoi(address.c_str() + colon + 1));
        ENetPeer* peer = enet_host_connect(host_, &addr, kChannels, 0);
        if (!peer) return 0;
        return track(peer);
    }

    bool send(ConnId conn, const std::vector<std::uint8_t>& bytes, Channel ch) override {
        auto it = peers_.find(conn);
        if (it == peers_.end()) return false;
        const enet_uint32 flags = ch == Channel::Reliable ? ENET_PACKET_FLAG_RELIABLE
                                                          : ENET_PACKET_FLAG_UNSEQUENCED;
        ENetPacket* p = enet_packet_create(bytes.data(), bytes.size(), flags);
        return enet_peer_send(it->second, static_cast<enet_uint8>(ch), p) == 0;
    }

    void disconnect(ConnId conn) override {
        auto it = peers_.find(conn);
        if (it == peers_.end()) return;
        enet_peer_disconnect_later(it->second, 0);
    }

    std::string peerAddress(ConnId conn, std::uint16_t listenPort) override {
        auto it = peers_.find(conn);
        if (it == peers_.end() || !listenPort) return {};
        char ip[64] = {};
        if (enet_address_get_host_ip(&it->second->address, ip, sizeof(ip)) != 0) return {};
        return std::string(ip) + ":" + std::to_string(listenPort);
    }

    bool poll(TransportEvent& out) override {
        if (!pending_.empty()) return pop(out);
        if (!host_) return false;
        ENetEvent ev;
        while (enet_host_service(host_, &ev, 0) > 0) {
            switch (ev.type) {
                case ENET_EVENT_TYPE_CONNECT:
                    pending_.push_back({TransportEvent::Type::Connected, track(ev.peer), {}});
                    break;
                case ENET_EVENT_TYPE_RECEIVE: {
                    const ConnId id = idOf(ev.peer);
                    std::vector<std::uint8_t> data(ev.packet->data, ev.packet->data + ev.packet->dataLength);
                    enet_packet_destroy(ev.packet);
                    if (id) pending_.push_back({TransportEvent::Type::Data, id, std::move(data)});
                    break;
                }
                case ENET_EVENT_TYPE_DISCONNECT: {
                    const ConnId id = idOf(ev.peer);
                    if (id) {
                        peers_.erase(id);
                        pending_.push_back({TransportEvent::Type::Disconnected, id, {}});
                    }
                    ev.peer->data = nullptr;
                    break;
                }
                default: break;
            }
        }
        return pop(out);
    }

private:
    ConnId track(ENetPeer* peer) {
        if (const ConnId existing = idOf(peer)) return existing;
        const ConnId id = next_++;
        peer->data = reinterpret_cast<void*>(static_cast<std::uintptr_t>(id));
        peers_[id] = peer;
        return id;
    }

    static ConnId idOf(ENetPeer* peer) {
        return static_cast<ConnId>(reinterpret_cast<std::uintptr_t>(peer->data));
    }

    bool pop(TransportEvent& out) {
        if (pending_.empty()) return false;
        out = std::move(pending_.front());
        pending_.pop_front();
        return true;
    }

    ENetHost* host_ = nullptr;
    std::unordered_map<ConnId, ENetPeer*> peers_;
    std::deque<TransportEvent> pending_;
    ConnId next_ = 1;
};

}  // namespace

std::unique_ptr<ITransport> makeEnetTransport() { return std::make_unique<EnetTransport>(); }

}  // namespace wp
