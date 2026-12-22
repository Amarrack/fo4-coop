#include <doctest/doctest.h>

#include <algorithm>

#include "wp/fling.h"

using namespace wp;
using namespace wp::fling;

namespace {
constexpr float kDt = 1.f / 60.f;

// Reads of an actor moving at a steady speed for a while; the last result.
Result run(Watch& w, Vec3& pos, Vec3 vel, float seconds, bool eligible = true) {
    Result r;
    for (float t = 0.f; t < seconds; t += kDt) {
        pos = pos + vel * kDt;
        r = w.step(pos, kDt, eligible);
        if (r.put) pos = r.putAt;
    }
    return r;
}
}  // namespace

TEST_CASE("fling: walking, stairs, a jump and a fall are left alone") {
    Watch w;
    Vec3 pos{100, 100, 6170};
    CHECK((run(w, pos, {300, 0, 0}, 2.f).action == Action::None));
    CHECK((run(w, pos, {200, 0, 150}, 2.f).action == Action::None));   // stairs
    CHECK((run(w, pos, {100, 0, 420}, 0.2f).action == Action::None));  // leaving the ground in a jump
    CHECK((run(w, pos, {0, 0, -2500}, 1.f).action == Action::None));   // a long fall
    CHECK_FALSE(w.holding());
}

TEST_CASE("fling: an actor shot upwards is put back where it stood, until it stops rising") {
    Watch w;
    Vec3 pos{-60218, 73184, 6196};
    const Vec3 stood = pos;
    run(w, pos, {0, 0, 0}, 0.5f);
    // Thrown: 3000 units a second straight up (the Deathclaw rose 2543 units in under a second).
    Result r;
    int reads = 0;
    Vec3 flying = pos;
    do {
        flying = flying + Vec3{0, 0, 3000} * kDt;
        r = w.step(flying, kDt, true);
        ++reads;
    } while (r.action == Action::None && reads < 60);
    CHECK((r.action == Action::Caught));
    CHECK(r.put);
    CHECK(r.putAt == stood);
    CHECK(flying.z - stood.z < 300.f);  // caught within a few meters, not at 36
    CHECK(w.holding());
    // The game keeps throwing it for a second: it never gets higher than a step.
    pos = r.putAt;
    float highest = 0.f;
    for (float t = 0.f; t < 1.f; t += kDt) {
        pos = pos + Vec3{0, 0, 3000} * kDt;
        highest = (std::max)(highest, pos.z - stood.z);
        r = w.step(pos, kDt, true);
        CHECK((r.action == Action::Hold));
        if (r.put) pos = r.putAt;
    }
    CHECK(highest <= 100.f);
    // The throw is over: it stands, and is let go.
    bool released = false;
    for (float t = 0.f; t < 1.f && !released; t += kDt) released = w.step(pos, kDt, true).action == Action::Released;
    CHECK(released);
    CHECK_FALSE(w.holding());
    CHECK((run(w, pos, {300, 0, 0}, 1.f).action == Action::None));
}

TEST_CASE("fling: a move by script, a hitch and one odd read are not a throw") {
    Watch w;
    Vec3 pos{0, 0, 100};
    run(w, pos, {0, 0, 0}, 0.5f);
    pos.z += 2500.f;  // moved to a roof in one read
    CHECK((w.step(pos, kDt, true).action == Action::None));
    CHECK((run(w, pos, {0, 0, 0}, 0.5f).action == Action::None));
    pos.z += 400.f;  // half a second without a read, then far above
    CHECK((w.step(pos, 0.5f, true).action == Action::None));
    run(w, pos, {0, 0, 0}, 0.5f);
    pos.z += 60.f;  // one read at 3600 a second, then nothing
    CHECK((w.step(pos, kDt, true).action == Action::None));
    CHECK((run(w, pos, {0, 0, 0}, 0.5f).action == Action::None));
    CHECK_FALSE(w.holding());
}

TEST_CASE("fling: sitting, riding and dead actors are never held") {
    Watch w;
    Vec3 pos{0, 0, 100};
    run(w, pos, {0, 0, 0}, 0.5f);
    CHECK((run(w, pos, {0, 0, 3000}, 1.f, false).action == Action::None));  // on a vertibird
    CHECK_FALSE(w.holding());
    // Caught, then it dies (or sits down): let go at once.
    run(w, pos, {0, 0, 0}, 0.5f);
    Vec3 up = pos;
    Result r;
    for (int i = 0; i < 30 && r.action != Action::Caught; ++i) {
        up.z += 3000.f * kDt;
        r = w.step(up, kDt, true);
    }
    REQUIRE((r.action == Action::Caught));
    CHECK((w.step(pos, kDt, false).action == Action::Released));
    CHECK_FALSE(w.holding());
}

TEST_CASE("fling: something that keeps lifting it is given up on after a while") {
    Watch w;
    Vec3 pos{0, 0, 100};
    run(w, pos, {0, 0, 0}, 0.5f);
    bool gaveUp = false;
    float held = 0.f;
    for (float t = 0.f; t < 10.f && !gaveUp; t += kDt) {
        pos.z += 3000.f * kDt;
        const auto r = w.step(pos, kDt, true);
        if (r.put) pos = r.putAt;
        if (w.holding()) held += kDt;
        gaveUp = r.action == Action::GaveUp;
    }
    CHECK(gaveUp);
    CHECK(held < 5.5f);
    // Left alone right after, even though it still rises.
    pos.z += 3000.f * kDt;
    CHECK((w.step(pos, kDt, true).action == Action::None));
    pos.z += 3000.f * kDt;
    CHECK((w.step(pos, kDt, true).action == Action::None));
}
