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
    s.locomotion = 2;
    s.animCount = 2;
    s.anim[0] = 312.5f;
    s.anim[1] = -90.0f;
    s.animBools = 0b11;
    s.flags = 0b101;
    s.health = 0.66f;
    auto bytes = encode(ActorSnapshot{s});
    CHECK(bytes.size() <= 46);  // design budget: ~40 bytes per actor, plus 2 anim floats
    auto m = decode(bytes);
    REQUIRE(m);
    auto d = std::get<ActorSnapshot>(*m).state;
    CHECK(d.id == 42);
    CHECK(d.pos.x == s.pos.x);
    CHECK(d.vel.x == doctest::Approx(350.0f).epsilon(0.001));
    CHECK(d.yaw == doctest::Approx(4.0f).epsilon(0.002));
    CHECK(d.flags == 0b101);
    CHECK(d.locomotion == 2);
    REQUIRE(d.animCount == 2);
    CHECK(d.anim[0] == doctest::Approx(312.5f).epsilon(0.001));
    CHECK(d.anim[1] == doctest::Approx(-90.0f).epsilon(0.001));
    CHECK(d.animBools == 0b11);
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

TEST_CASE("Welcome carries the host's difficulty and rejects values past Survival") {
    Welcome w;
    w.yourId = 2;
    w.difficulty = kDifficultySurvival;
    w.players.push_back({0, "Host"});
    auto back = decode(encode(w));
    REQUIRE(back);
    auto* got = std::get_if<Welcome>(&*back);
    REQUIRE(got);
    CHECK(got->difficulty == kDifficultySurvival);
    CHECK(got->players.size() == 1);

    w.difficulty = 7;  // fits in the 3-bit field but is not a game difficulty
    CHECK_FALSE(decode(encode(w)));
}
