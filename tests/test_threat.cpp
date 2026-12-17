#include <doctest/doctest.h>

#include "wp/threat.h"

using namespace wp::threat;

namespace {
constexpr PlayerId kHost = 1, kGuest = 2, kThird = 3;

PlayerView view(PlayerId p, float distance, bool seen = true, bool sneaking = false, bool downed = false) {
    return {p, distance, seen, sneaking, downed};
}

Order only(const std::vector<Order>& orders, EnemyId enemy) {
    for (const auto& o : orders)
        if (o.enemy == enemy) return o;
    FAIL("no order for the enemy");
    return {};
}

// One round for one enemy that sees both players the same way.
Order round(Director& d, EnemyId enemy, PlayerId gameTarget, std::vector<PlayerView> views, float dt = 0.5f) {
    d.observe(enemy, gameTarget, std::move(views));
    return only(d.decide(dt), enemy);
}
}  // namespace

TEST_CASE("threat: an enemy keeps the game's target until someone else earns it") {
    Director d;
    auto o = round(d, 100, kHost, {view(kHost, 10), view(kGuest, 10)});
    CHECK(o.target == kHost);
    CHECK((o.reason == Reason::First));
    CHECK(o.changed);
    o = round(d, 100, kHost, {view(kHost, 10), view(kGuest, 10)});
    CHECK(o.target == kHost);
    CHECK((o.reason == Reason::Keep));
    CHECK_FALSE(o.changed);
}

TEST_CASE("threat: damage counts more than closeness, and closeness more than sight") {
    Director d;
    // The guest stands far away but does the damage.
    round(d, 100, kHost, {view(kHost, 2), view(kGuest, 40)});
    d.damage(100, kGuest, 0.10f);
    const auto o = round(d, 100, kHost, {view(kHost, 2), view(kGuest, 40)});
    CHECK(o.target == kGuest);
    CHECK((o.reason == Reason::Higher));

    // Same sight, different distance: the nearer one builds more.
    Director e;
    for (int i = 0; i < 10; ++i) round(e, 7, 0, {view(kHost, 45), view(kGuest, 3)});
    CHECK(e.threat(7, kGuest) > e.threat(7, kHost));
    // Seen and far against unseen and near: closeness still wins.
    Director f;
    for (int i = 0; i < 4; ++i) round(f, 7, 0, {view(kHost, 30, true), view(kGuest, 1, false)});
    CHECK(f.threat(7, kGuest) > f.threat(7, kHost));
}

TEST_CASE("threat: a switch needs 30% more threat") {
    Rules r;
    r.closePerSec = 0;
    r.sightPerSec = 0;
    r.fadePerSec = 0;
    Director d(r);
    round(d, 100, kHost, {view(kHost, 5), view(kGuest, 5)});
    d.damage(100, kHost, 0.10f);   // 10
    d.damage(100, kGuest, 0.12f);  // 12: more, but not 30% more
    auto o = round(d, 100, kHost, {view(kHost, 5), view(kGuest, 5)});
    CHECK(o.target == kHost);
    d.damage(100, kGuest, 0.02f);  // 14 > 13
    o = round(d, 100, kHost, {view(kHost, 5), view(kGuest, 5)});
    CHECK(o.target == kGuest);
    CHECK((o.reason == Reason::Higher));
}

TEST_CASE("threat: a hard hit taunts at once and beats stickiness, for a while") {
    Rules r;
    r.closePerSec = 0;
    r.sightPerSec = 0;
    r.fadePerSec = 0;
    Director d(r);
    round(d, 100, kHost, {view(kHost, 5), view(kGuest, 5)});
    d.damage(100, kHost, 0.20f);
    d.damage(100, kHost, 0.20f);
    d.damage(100, kHost, 0.20f);   // 60 for the host, in hits too small to taunt
    round(d, 100, kHost, {view(kHost, 5), view(kGuest, 5)});
    d.damage(100, kGuest, 0.25f);  // one hard hit: only 25 threat
    auto o = round(d, 100, kHost, {view(kHost, 5), view(kGuest, 5)});
    CHECK(o.target == kGuest);
    CHECK((o.reason == Reason::Taunt));
    // The taunt runs out after 4 s; the host's threat is still far higher.
    for (int i = 0; i < 9; ++i) o = round(d, 100, kGuest, {view(kHost, 5), view(kGuest, 5)});
    CHECK(o.target == kHost);
}

TEST_CASE("threat: a sneak attack by someone the enemy is not fighting is not a taunt") {
    Rules r;
    r.closePerSec = 0;
    r.sightPerSec = 0;
    r.fadePerSec = 0;
    Director d(r);
    round(d, 100, kHost, {view(kHost, 5), view(kGuest, 20, true, true)});
    d.damage(100, kHost, 0.20f);
    d.damage(100, kGuest, 0.40f);  // a hard hit from stealth
    const auto o = round(d, 100, kHost, {view(kHost, 5), view(kGuest, 20, true, true)});
    CHECK(o.target == kHost);
    CHECK(d.threat(100, kGuest) == doctest::Approx(10.f));  // a quarter of 40
}

TEST_CASE("threat: sneaking builds threat slowly") {
    Director d;
    for (int i = 0; i < 6; ++i) round(d, 100, 0, {view(kHost, 10), view(kGuest, 10, true, true)});
    CHECK(d.threat(100, kGuest) == doctest::Approx(d.threat(100, kHost) * 0.25f).epsilon(0.02));
}

TEST_CASE("threat: a target out of sight for 3 s is dropped for one in sight") {
    Director d;
    d.observe(100, kHost, {view(kHost, 5), view(kGuest, 30)});
    d.decide(0.5f);
    d.damage(100, kHost, 0.20f);
    Order o;
    for (int i = 0; i < 5; ++i) o = round(d, 100, kHost, {view(kHost, 5, false), view(kGuest, 30)});
    CHECK(o.target == kHost);  // 2.5 s unseen: still on it
    o = round(d, 100, kHost, {view(kHost, 5, false), view(kGuest, 30)});
    CHECK(o.target == kGuest);
    CHECK((o.reason == Reason::LostSight));
    const float before = d.threat(100, kHost);
    round(d, 100, kGuest, {view(kHost, 5, false), view(kGuest, 30)}, 1.f);
    CHECK(d.threat(100, kHost) == doctest::Approx(before * 0.5f));
}

TEST_CASE("threat: a downed player is ignored unless nobody else is left") {
    Director d;
    round(d, 100, kHost, {view(kHost, 5), view(kGuest, 20)});
    d.damage(100, kHost, 0.20f);
    auto o = round(d, 100, kHost, {view(kHost, 5, true, false, true), view(kGuest, 20)});
    CHECK(o.target == kGuest);
    CHECK((o.reason == Reason::Downed));
    o = round(d, 100, kGuest, {view(kHost, 5, true, false, true), view(kGuest, 20, true, false, true)});
    CHECK(o.target != 0);  // both down: one of them is still attacked
}

TEST_CASE("threat: a player beyond 50 m is dropped with its threat") {
    Director d;
    round(d, 100, kHost, {view(kHost, 5), view(kGuest, 20)});
    d.damage(100, kHost, 0.20f);
    const auto o = round(d, 100, kHost, {view(kHost, 51), view(kGuest, 20)});
    CHECK(o.target == kGuest);
    CHECK((o.reason == Reason::TooFar));
    CHECK(d.threat(100, kHost) == 0.f);
    // Everyone too far: the enemy is left to the game.
    const auto none = round(d, 100, kGuest, {view(kHost, 60), view(kGuest, 70)});
    CHECK(none.target == 0);
    CHECK((none.reason == Reason::None));
}

TEST_CASE("threat: helpers count for their player, in part") {
    Rules r;
    r.closePerSec = 0;
    r.sightPerSec = 0;
    r.fadePerSec = 0;
    Director d(r);
    round(d, 100, 0, {view(kHost, 5), view(kGuest, 5)});
    d.damage(100, kHost, 0.50f, true);  // the host's companion: no taunt, half the threat
    CHECK(d.threat(100, kHost) == doctest::Approx(25.f));
    d.damage(100, kGuest, 0.20f);
    const auto o = round(d, 100, 0, {view(kHost, 5), view(kGuest, 5)});
    CHECK(o.target == kHost);
}

TEST_CASE("threat: no more than 60% of the enemies on one player") {
    Director d;
    const std::vector<PlayerView> both{view(kHost, 5), view(kGuest, 25)};
    std::vector<Order> orders;
    for (int roundNo = 0; roundNo < 6; ++roundNo) {
        for (EnemyId e = 1; e <= 5; ++e) d.observe(e, kHost, both);
        orders = d.decide(0.5f);
        int onHost = 0, onGuest = 0, changed = 0;
        for (const auto& o : orders) {
            onHost += o.target == kHost;
            onGuest += o.target == kGuest;
            changed += o.changed;
        }
        CHECK(onHost == 3);
        CHECK(onGuest == 2);
        if (roundNo > 0) CHECK(changed == 0);  // the same enemies stay moved
    }
    // Alone, nothing is spread.
    Director solo;
    for (EnemyId e = 1; e <= 4; ++e) solo.observe(e, kHost, {view(kHost, 5)});
    for (const auto& o : solo.decide(0.5f)) CHECK(o.target == kHost);
    // A taunted enemy is not moved away.
    Director t;
    for (EnemyId e = 1; e <= 2; ++e) t.observe(e, kHost, both);
    t.decide(0.5f);
    t.damage(1, kHost, 0.5f);
    t.damage(2, kHost, 0.5f);
    for (EnemyId e = 1; e <= 2; ++e) t.observe(e, kHost, both);
    for (const auto& o : t.decide(0.5f)) CHECK(o.target == kHost);
}

TEST_CASE("threat: three players, and enemies that are gone are forgotten") {
    Director d;
    for (EnemyId e = 1; e <= 6; ++e) d.observe(e, kHost, {view(kHost, 5), view(kGuest, 10), view(kThird, 15)});
    int load[4] = {};
    for (const auto& o : d.decide(0.5f)) ++load[o.target];
    CHECK(load[kHost] == 3);  // 60% of 6
    CHECK(load[kGuest] + load[kThird] == 3);
    CHECK(d.enemyCount() == 6);
    for (int i = 0; i < 25; ++i) d.decide(0.5f);
    CHECK(d.enemyCount() == 0);
}
