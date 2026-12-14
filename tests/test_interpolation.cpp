#include <doctest/doctest.h>

#include <numbers>

#include "wp/interpolation.h"

using namespace wp;

static ActorState at(Tick t, float x, float vx = 0, float yaw = 0) {
    ActorState s;
    s.id = 1;
    s.tick = t;
    s.pos = {x, 0, 0};
    s.vel = {vx, 0, 0};
    s.yaw = yaw;
    return s;
}

TEST_CASE("interpolates between snapshots") {
    SnapshotBuffer b;
    b.push(at(10, 0));
    b.push(at(20, 100));
    CHECK(b.sample(15)->pos.x == doctest::Approx(50));
    CHECK(b.sample(5)->pos.x == doctest::Approx(0));
}

TEST_CASE("extrapolates with velocity, then holds") {
    SnapshotBuffer b;
    b.push(at(10, 0, 300));  // 300 units/s = 10 units per tick at 30 Hz
    CHECK(b.sample(13)->pos.x == doctest::Approx(30));
    CHECK(b.sample(100, 6)->pos.x == doctest::Approx(60));
}

TEST_CASE("drops stale and duplicate snapshots") {
    SnapshotBuffer b;
    b.push(at(20, 100));
    b.push(at(10, 0));
    b.push(at(20, 5));
    CHECK(b.size() == 1);
}

TEST_CASE("yaw takes the short way round") {
    const float pi = std::numbers::pi_v<float>;
    CHECK(lerpAngle(2 * pi - 0.1f, 0.1f, 0.5f) == doctest::Approx(0.0f).epsilon(0.001));
}

TEST_CASE("teleports snap instead of sliding across the map") {
    SnapshotBuffer b;
    b.push(at(10, 0));
    auto far = at(11, 50000);
    b.push(far);
    CHECK(b.sample(10.5)->pos.x == doctest::Approx(0));
    CHECK(b.sample(11)->pos.x == doctest::Approx(50000));
    SnapshotBuffer c;
    c.push(at(10, 0));
    auto flagged = at(11, 10);
    flagged.flags = ActorFlags::kTeleported;
    c.push(flagged);
    CHECK(c.sample(10.5)->pos.x == doctest::Approx(0));
}

TEST_CASE("render delay grows with jitter and stays small on a steady link") {
    SnapshotBuffer steady, shaky;
    for (Tick t = 1; t <= 60; ++t) {
        steady.push(at(t, float(t)), t + 5.0);
        const double noise = (t % 3 == 0) ? 4.0 : 0.0;  // every third packet 4 ticks late
        shaky.push(at(t, float(t)), t + 5.0 + noise);
    }
    CHECK(steady.renderDelay() == doctest::Approx(2.0).epsilon(0.05));
    CHECK(shaky.renderDelay() > 3.0);
    // sampleNow maps local time to sender time: at local 65 the sender is at ~60, minus delay.
    auto s = steady.sampleNow(65.0);
    REQUIRE(s);
    CHECK(s->pos.x == doctest::Approx(58.0).epsilon(0.05));
}

TEST_CASE("animation floats blend between snapshots") {
    SnapshotBuffer b;
    auto a = at(10, 0);
    a.animCount = 1;
    a.anim[0] = 0;
    auto c = at(20, 0);
    c.animCount = 1;
    c.anim[0] = 200;
    b.push(a);
    b.push(c);
    CHECK(b.sample(15)->anim[0] == doctest::Approx(100));
}

TEST_CASE("whole-number animation values switch, they don't blend") {
    SnapshotBuffer b;
    auto a = at(10, 0);
    a.animCount = 2;
    a.anim[0] = 3;
    a.anim[1] = 100;
    a.animStepped = 0b01;
    auto c = at(20, 0);
    c.animCount = 2;
    c.anim[0] = 7;
    c.anim[1] = 200;
    c.animStepped = 0b01;
    b.push(a);
    b.push(c);
    CHECK(b.sample(12)->anim[0] == 3);
    CHECK(b.sample(18)->anim[0] == 7);
    CHECK(b.sample(15)->anim[1] == doctest::Approx(150));
}
