#pragma once
// Transport abstraction. Sessions only see connections and byte packets, so the
// same session code runs over Steam Networking Sockets, ENet or in-memory loopback.
#include <cstdint>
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
};

// ENet over UDP. Address format "host:port".
std::unique_ptr<ITransport> makeEnetTransport();

// In-memory transports for tests: every endpoint made from the same hub can
// reach the others by name. connect("host") reaches the endpoint that listened.
class LoopbackHub;
std::shared_ptr<LoopbackHub> makeLoopbackHub();
std::unique_ptr<ITransport> makeLoopbackTransport(std::shared_ptr<LoopbackHub> hub);
// Drops every unreliable packet whose sequence number is a multiple of `n` (0 = never).
void setLoopbackUnreliableDrop(LoopbackHub& hub, int n);

}  // namespace wp
