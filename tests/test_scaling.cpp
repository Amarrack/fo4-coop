#include <doctest/doctest.h>

#include <vector>

#include "wp/messages.h"
#include "wp/scaling.h"
#include "wp/session.h"

using namespace wp;
using namespace wp::scaling;

TEST_CASE("scaling: the Normal table of the design") {
    const Rules r = rulesFor(Mode::Normal);
    CHECK(healthFactor(r, 1) == doctest::Approx(1.0f));
    CHECK(healthFactor(r, 2) == doctest::Approx(1.6f));
    CHECK(healthFactor(r, 3) == doctest::Approx(2.2f));
    CHECK(healthFactor(r, 4) == doctest::Approx(2.8f));
    CHECK(damageFactor(r, 1) == doctest::Approx(1.0f));
    CHECK(damageFactor(r, 2) == doctest::Approx(1.1f));
    CHECK(damageFactor(r, 4) == doctest::Approx(1.3f));
    CHECK(legendaryFactor(r, 2) == doctest::Approx(1.25f));
    CHECK(legendaryFactor(r, 4) == doctest::Approx(1.75f));
    // A hit that would take 160 health off takes 100 off with two players near.
    CHECK(160.f * keptShare(r, 2) == doctest::Approx(100.f));
}

TEST_CASE("scaling: Hard adds 80% health and 15% damage a player; Off changes nothing") {
    const Rules hard = rulesFor(Mode::Hard);
    CHECK(healthFactor(hard, 4) == doctest::Approx(3.4f));
    CHECK(damageFactor(hard, 4) == doctest::Approx(1.45f));
    const Rules off = rulesFor(Mode::Off);
    CHECK_FALSE(off.on());
    CHECK(healthFactor(off, 4) == doctest::Approx(1.f));
    CHECK(damageFactor(off, 4) == doctest::Approx(1.f));
    CHECK(legendaryFactor(off, 4) == doctest::Approx(1.f));
    CHECK(keptShare(off, 4) == doctest::Approx(1.f));
}

TEST_CASE("scaling: only players near the fight count") {
    const Rules r = rulesFor(Mode::Normal);  // 115 m = 8050 units
    const Vec3 fight{1000, 1000, 0};
    const std::vector<Vec3> party{{1200, 900, 0}, {5000, 4000, 100}, {1000, 20000, 0}, {-90000, 0, 0}};
    CHECK(playersNear(r, fight, party) == 2);
    // The one exploring alone elsewhere fights 1-player enemies.
    CHECK(playersNear(r, {-90000, 500, 0}, party) == 1);
    // Never under one: the fight has whoever is in it, even with no position known.
    CHECK(playersNear(r, fight, {}) == 1);
    CHECK(playersNear(r, {0, 0, 90000}, party) == 1);
    // More players than the session allows don't run the numbers away.
    const std::vector<Vec3> crowd(20, fight);
    CHECK(playersNear(r, fight, crowd) == kMaxCounted);
    CHECK(healthFactor(r, 50) == doctest::Approx(healthFactor(r, kMaxCounted)));
}

TEST_CASE("scaling: numbers from another PC are held to sane ones") {
    const Rules r = clamped({60000, 9000, 700, 65000});
    CHECK(r.healthStep == kMaxStep);
    CHECK(r.damageStep == kMaxStep);
    CHECK(r.legendaryStep == kMaxStep);
    CHECK(r.rangeMeters == kMaxRange);
    CHECK((clamped(rulesFor(Mode::Normal)) == rulesFor(Mode::Normal)));
}

TEST_CASE("scaling: the host's rules reach every guest, also who joins later, and again when they change") {
    std::vector<PartyScaling> aHeard, bHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionConfig hc, ac, bc;
    hc.playerName = "Host";
    ac.playerName = "A";
    bc.playerName = "B";
    hc.loadOrderHash = ac.loadOrderHash = bc.loadOrderHash = 7;
    SessionCallbacks aCb, bCb;
    aCb.onPartyScaling = [&](const PartyScaling& s) { aHeard.push_back(s); };
    bCb.onPartyScaling = [&](const PartyScaling& s) { bHeard.push_back(s); };
    HostSession host(*hostNet, hc, {});
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, ac, aCb), b(*bNet, bc, bCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    const PartyScaling normal{60, 10, 25, 115}, hard{80, 15, 25, 115};
    host.setPartyScaling(normal);
    a.join("host");
    pump();
    REQUIRE(aHeard.size() == 1);  // on joining
    CHECK((aHeard[0] == normal));

    host.setPartyScaling(normal);  // the same again: nothing sent
    pump();
    CHECK(aHeard.size() == 1);

    host.setPartyScaling(hard);
    pump();
    REQUIRE(aHeard.size() == 2);
    CHECK((aHeard[1] == hard));

    b.join("host");
    pump();
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0] == hard));

    const auto back = decode(encode(hard));
    REQUIRE(back.has_value());
    CHECK((std::get<PartyScaling>(*back) == hard));
    CHECK(isReliable(PartyScaling{}));
}
