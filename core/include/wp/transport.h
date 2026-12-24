#pragma once
// Transport abstraction. Sessions only see connections and byte packets, so the
// same session code runs over Steam Networking Sockets, ENet or in-memory loopback.
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "wp/types.h"

namespace wp {

enum class Channel : std::uint8_t { Unreliable = 0, Reliable = 1 };

struct TransportEvent {
    enum class Type { Connected, Disconnected, Data } type = Type::Data;
    ConnId conn = 0;
    std::vector<std::uint8_t> data;
};

class ITransport {
public:
    virtual ~ITransport() = default;
    // Host side: start accepting connections.
    virtual bool listen(std::uint16_t port) = 0;
    // Guest side: begins connecting; a Connected event follows on success.
    virtual ConnId connect(const std::string& address) = 0;
    virtual bool send(ConnId conn, const std::vector<std::uint8_t>& bytes, Channel ch) = 0;
    virtual void disconnect(ConnId conn) = 0;
    // Pumps the network and returns the next event, if any.
    virtual bool poll(TransportEvent& out) = 0;
    // Host side: the address at which other players could connect to the player behind
    // `conn` if that player hosted ("steam:<id>", or its IP with `listenPort`). Empty when
    // the transport can't tell or `listenPort` is needed and 0.
    virtual std::string peerAddress(ConnId conn, std::uint16_t listenPort) {
        (void)conn;
        (void)listenPort;
        return {};
    }
};

// ENet over UDP. Address format "host:port".
std::unique_ptr<ITransport> makeEnetTransport();

// Several transports behind one, so a host can take Steam and direct-IP guests at once.
// listen() starts every transport (true if any started). connect() goes to the first
// route whose prefix starts the address (e.g. "steam:"), else to the last route.
// Connection ids are the multiplexer's own, unique across all routes.
struct TransportRoute {
    std::string prefix;  // "" matches nothing on its own; the last route is the default
    std::unique_ptr<ITransport> transport;
};
std::unique_ptr<ITransport> makeMultiTransport(std::vector<TransportRoute> routes);

// In-memory transports for tests: every endpoint made from the same hub can
// reach the others by name. connect("host") reaches the endpoint that listened.
class LoopbackHub;
std::shared_ptr<LoopbackHub> makeLoopbackHub();
std::unique_ptr<ITransport> makeLoopbackTransport(std::shared_ptr<LoopbackHub> hub);
// Drops every unreliable packet whose sequence number is a multiple of `n` (0 = never).
void setLoopbackUnreliableDrop(LoopbackHub& hub, int n);

// Bad-network simulation for the bot and tests: wraps a transport and delays its
// outgoing packets, and drops a share of unreliable ones. Reliable packets keep
// their order and are never dropped (the real transports guarantee that too).
struct Impairment {
    double latencyMs = 0;     // one-way delay added to every packet
    double jitterMs = 0;      // plus a random 0..jitter on top
    double lossPercent = 0;   // unreliable packets dropped, 0..100
    std::uint32_t seed = 1;
};
// `nowMs` defaults to a steady clock; tests pass their own.
std::unique_ptr<ITransport> makeImpairedTransport(std::unique_ptr<ITransport> inner, Impairment imp,
                                                  std::function<double()> nowMs = {});

}  // namespace wp
