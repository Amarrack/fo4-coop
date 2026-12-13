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
