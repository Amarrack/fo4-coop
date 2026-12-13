#include <doctest/doctest.h>

#include <chrono>
#include <thread>

#include "wp/session.h"

using namespace wp;

TEST_CASE("host and guest handshake over real UDP (ENet, localhost)") {
    auto hostNet = makeEnetTransport();
    auto guestNet = makeEnetTransport();
    SessionConfig hc;
    hc.playerName = "Host";
    SessionConfig gc;
    gc.playerName = "Guest";
    HostSession host(*hostNet, hc);
    REQUIRE(host.start(27655));
    ClientSession guest(*guestNet, gc);
    REQUIRE(guest.join("127.0.0.1:27655"));
    for (Tick t = 1; t < 200 && guest.state() != ClientSession::State::InSession; ++t) {
        host.update(t);
        guest.update(t);
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    CHECK(guest.state() == ClientSession::State::InSession);
    CHECK(host.players().size() == 2);
}
