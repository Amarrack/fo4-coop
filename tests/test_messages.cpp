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

TEST_CASE("the furniture an actor uses travels with its state, and costs one bit when there is none") {
    ActorState s;
    s.id = 7;
    const auto plain = encode(ActorSnapshot{s}).size();
    s.furniture = 0xFF00ABCDu;
    s.furnitureBase = 0x0011E1C7u;
    const auto bytes = encode(ActorSnapshot{s});
    CHECK(bytes.size() <= plain + 8);
    auto m = decode(bytes);
    REQUIRE(m);
    auto d = std::get<ActorSnapshot>(*m).state;
    CHECK(d.furniture == 0xFF00ABCDu);
    CHECK(d.furnitureBase == 0x0011E1C7u);
    s.furniture = 0;
    s.furnitureBase = 0;
    d = std::get<ActorSnapshot>(*decode(encode(ActorSnapshot{s}))).state;
    CHECK(d.furniture == 0);
    CHECK(d.furnitureBase == 0);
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

TEST_CASE("Appearance and Equipment round-trip") {
    Appearance a;
    a.avatar = 9;
    a.female = true;
    a.race = 0x00013746;
    a.headParts = {0x1, 0x2, 0x3};
    a.hairColor = 0x55;
    a.morphWeight[1] = 0.75f;
    a.height = 1.02f;
    a.regionSliders = {0.1f, -0.2f};
    a.morphSliders = {{7, 0.5f}, {8, -1.0f}};
    BoneSlider b;
    b.key = 42;
    b.t[8] = 1.5f;
    a.boneSliders.push_back(b);
    a.bodyTint[0] = 0x5A;
    a.bodyTint[3] = 0xFF;
    a.tints.push_back({1, 0x0C12, 80, 0xFF3A2410, 7});
    a.tints.push_back({0, 0x0201, 35, 0, 0});
    auto back = decode(encode(a));
    REQUIRE(back);
    auto* got = std::get_if<Appearance>(&*back);
    REQUIRE(got);
    CHECK(got->female);
    CHECK(got->race == 0x00013746);
    CHECK(got->headParts.size() == 3);
    CHECK(got->morphWeight[1] == doctest::Approx(0.75f));
    CHECK(got->morphSliders.size() == 2);
    CHECK(got->morphSliders[1].second == doctest::Approx(-1.0f));
    REQUIRE(got->boneSliders.size() == 1);
    CHECK(got->boneSliders[0].t[8] == doctest::Approx(1.5f));
    CHECK(got->bodyTint[0] == 0x5A);
    CHECK(got->bodyTint[3] == 0xFF);
    REQUIRE(got->tints.size() == 2);
    CHECK(got->tints[0] == a.tints[0]);
    CHECK(got->tints[1] == a.tints[1]);
    CHECK(isReliable(a));

    Equipment e;
    e.avatar = 9;
    e.items.push_back({0x0001EED7, {0x0004F21D, 0x00184C1F}});
    e.items.push_back({0x00021B3B, {}});
    auto eb = decode(encode(e));
    REQUIRE(eb);
    auto* ge = std::get_if<Equipment>(&*eb);
    REQUIRE(ge);
    REQUIRE(ge->items.size() == 2);
    CHECK(ge->items[0] == e.items[0]);
    CHECK(ge->items[1].mods.empty());
}

TEST_CASE("animation values: whole numbers travel exactly, big numbers aren't clipped") {
    ActorState s;
    s.id = 7;
    s.tick = 5;
    s.animCount = 6;
    s.anim = {};
    s.anim[0] = 500.0f;         // a speed
    s.anim[1] = 3.0f;           // a state id
    s.anim[2] = 70000.0f;       // a large state id
    s.anim[3] = -4.0f;          // a negative whole number
    s.anim[4] = 5000.5f;        // a number outside the compact range
    s.anim[5] = 0.25f;
    s.animStepped = 0b001110;
    s.animBools = (1u << 20) | 1u;
    auto m = decode(encode(ActorSnapshot{s}));
    REQUIRE(m);
    const auto d = std::get<ActorSnapshot>(*m).state;
    REQUIRE(d.animCount == 6);
    CHECK(d.anim[0] == doctest::Approx(500.0f).epsilon(0.001));
    CHECK(d.anim[1] == 3.0f);
    CHECK(d.anim[2] == 70000.0f);
    CHECK(d.anim[3] == -4.0f);
    CHECK(d.anim[4] == 5000.5f);
    CHECK(d.anim[5] == doctest::Approx(0.25f).epsilon(0.2));
    CHECK(d.animStepped == 0b001110);
    CHECK(d.animBools == ((1u << 20) | 1u));
}

TEST_CASE("a full list of animation values fits in one snapshot") {
    ActorState s;
    s.id = 7;
    s.animCount = static_cast<std::uint8_t>(kMaxAnimFloats);
    for (int i = 0; i < kMaxAnimFloats; ++i) {
        s.anim[static_cast<std::size_t>(i)] = static_cast<float>(i);
        if (i % 2) s.animStepped |= std::uint64_t{1} << i;
    }
    s.animBools = 0xFFFFFFFFu;
    const auto bytes = encode(ActorSnapshot{s});
    CHECK(bytes.size() <= 160);
    auto m = decode(bytes);
    REQUIRE(m);
    const auto d = std::get<ActorSnapshot>(*m).state;
    REQUIRE(d.animCount == kMaxAnimFloats);
    CHECK(d.anim[kMaxAnimFloats - 1] == static_cast<float>(kMaxAnimFloats - 1));
    CHECK(d.animStepped == s.animStepped);
    CHECK(d.animBools == 0xFFFFFFFFu);
}

TEST_CASE("NPC announcements round-trip and are reliable") {
    const auto spawn = decode(encode(NpcSpawn{42, 0x0001CA7Du, 0x00023F1Cu}));
    REQUIRE(spawn);
    const auto s = std::get<NpcSpawn>(*spawn);
    CHECK(s.id == 42);
    CHECK(s.refForm == 0x0001CA7Du);
    CHECK(s.baseForm == 0x00023F1Cu);
    const auto gone = decode(encode(NpcGone{42}));
    REQUIRE(gone);
    CHECK(std::get<NpcGone>(*gone).id == 42);
    CHECK(isReliable(NpcSpawn{}));
    CHECK(isReliable(NpcGone{}));

    ActorState st;
    st.id = 42;
    st.flags = ActorFlags::kDead | ActorFlags::kPartyKill | ActorFlags::kWeaponDrawn;
    const auto snap = decode(encode(ActorSnapshot{st}));
    REQUIRE(snap);
    CHECK(std::get<ActorSnapshot>(*snap).state.flags == (ActorFlags::kDead | ActorFlags::kPartyKill | ActorFlags::kWeaponDrawn));
}
