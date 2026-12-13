#include <doctest/doctest.h>

#include "wp/messages.h"

using namespace wp;

TEST_CASE("Hello round-trips") {
    Hello h{kProtocolVersion, "1.11.240", "0.1.0", 0xABCDEF0123456789ull, "Nate"};
    auto m = decode(encode(h));
    REQUIRE(m);
    auto& d = std::get<Hello>(*m);
    CHECK(d.gameVersion == "1.11.240");
    CHECK(d.loadOrderHash == 0xABCDEF0123456789ull);
    CHECK(d.name == "Nate");
}

TEST_CASE("ActorSnapshot round-trips with bounded error and is small") {
    ActorState s;
    s.id = 42;
    s.tick = 1000;
    s.pos = {-81234.5f, 90210.25f, 3120.0f};
    s.vel = {350.0f, -120.0f, 0.0f};
    s.yaw = 4.0f;
    s.anim = 7;
    s.flags = 0b101;
    s.health = 0.66f;
    auto bytes = encode(ActorSnapshot{s});
    CHECK(bytes.size() <= 40);  // design budget: about 40 bytes per actor
    auto m = decode(bytes);
    REQUIRE(m);
    auto d = std::get<ActorSnapshot>(*m).state;
    CHECK(d.id == 42);
    CHECK(d.pos.x == s.pos.x);
    CHECK(d.vel.x == doctest::Approx(350.0f).epsilon(0.001));
    CHECK(d.yaw == doctest::Approx(4.0f).epsilon(0.002));
    CHECK(d.flags == 0b101);
    CHECK(d.health == doctest::Approx(0.66f).epsilon(0.01));
}

TEST_CASE("truncated and unknown packets are rejected") {
    auto bytes = encode(Hello{kProtocolVersion, "1.11.240", "0.1.0", 1, "Nate"});
    bytes.resize(bytes.size() / 2);
    CHECK_FALSE(decode(bytes));
    CHECK_FALSE(decode({0xEE, 0x00}));
    CHECK_FALSE(decode({}));
}

TEST_CASE("snapshots are unreliable, events are reliable") {
    CHECK_FALSE(isReliable(ActorSnapshot{}));
    CHECK(isReliable(InteractRequest{}));
    CHECK(isReliable(HitEvent{}));
}
