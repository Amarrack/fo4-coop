#include <doctest/doctest.h>

#include <algorithm>
#include <string>
#include <utility>
#include <vector>

#include "wp/drift.h"
#include "wp/session.h"
#include "wp/transport.h"

using namespace wp;
using drift::Verdict;

namespace {
constexpr std::uint32_t kDoor = 0x0005C66C, kBarrel = 0x000A11CE, kGun = 0x001F2A30, kRaider = 0x0003B5D2,
                        kQuest = 0x0001F25E;
StateEntry door(std::uint16_t v) { return {StateKind::Door, kDoor, v}; }
}  // namespace

TEST_CASE("drift: a difference is watched first, put right when it stands, and settles") {
    drift::Referee r;
    Tick now = 100;
    CHECK(r.judge(door(0), 0, now) == Verdict::Same);
    CHECK(r.judge(door(0), std::nullopt, now) == Verdict::Unknown);      // not loaded on the host, nothing remembered
    CHECK(r.judge(door(0), 1, now) == Verdict::Watching);                // may be on its way
    CHECK(r.judge(door(0), 1, now + kTickRate) == Verdict::Watching);    // one second: too soon
    CHECK(r.judge(door(0), 1, now + kTickRate * 2) == Verdict::Fix);
    CHECK(r.fixesOf(StateKind::Door, kDoor) == 1);
    CHECK(r.judge(door(1), 1, now + kTickRate * 3) == Verdict::Settled); // the guest's door is open now
    CHECK(r.suspects() == 0);
    CHECK(r.judge(door(1), 1, now + kTickRate * 4) == Verdict::Same);
}

TEST_CASE("drift: a change that was only on its way is never put right") {
    drift::Referee r;
    CHECK(r.judge(door(1), 0, 10) == Verdict::Watching);   // the guest just opened it; the host hasn't heard yet
    CHECK(r.judge(door(1), 1, 200) == Verdict::Same);      // now it has
    // The guest's door moved on in between two looks: the clock starts again.
    CHECK(r.judge(door(0), 1, 300) == Verdict::Watching);
    CHECK(r.judge(door(1), 0, 300 + kTickRate * 5) == Verdict::Watching);
}

TEST_CASE("drift: what won't be put right is told a few times, with more time each, then given up") {
    drift::Referee r;
    Tick now = 0;
    int fixes = 0, gaveUp = 0, stuck = 0;
    for (int i = 0; i < 120; ++i, now += kTickRate) {  // two minutes, a look a second
        const auto v = r.judge(door(0), 1, now);
        if (v == Verdict::Fix) ++fixes;
        if (v == Verdict::GaveUp) ++gaveUp;
        if (v == Verdict::Stuck) ++stuck;
    }
    CHECK(fixes == 3);
    CHECK(gaveUp == 1);
    CHECK(stuck > 50);
}

TEST_CASE("drift: some things only go one way") {
    CHECK(drift::fixable(StateKind::Destruction, 1, 4));
    CHECK(!drift::fixable(StateKind::Destruction, 4, 1));  // nothing un-explodes
    CHECK(drift::fixable(StateKind::Item, 1, 0));
    CHECK(!drift::fixable(StateKind::Item, 0, 1));         // an item is not made anew
    CHECK(drift::fixable(StateKind::QuestStage, 10, 30));
    CHECK(!drift::fixable(StateKind::QuestStage, 30, 10));
    CHECK(drift::fixable(StateKind::Actor, 1, 0));
    CHECK(drift::fixable(StateKind::Actor, 0, 1));

    drift::Referee r;
    const StateEntry burnt{StateKind::Destruction, kBarrel, 4};
    CHECK(r.judge(burnt, 1, 0) == Verdict::Ahead);                 // said once
    CHECK(r.judge(burnt, 1, kTickRate * 10) == Verdict::Stuck);
    CHECK(r.judge(burnt, 4, kTickRate * 20) == Verdict::Same);     // the host's barrel caught up
    // The other way round it is put right like anything else.
    const StateEntry whole{StateKind::Destruction, kBarrel, 0};
    CHECK(r.judge(whole, 4, kTickRate * 30) == Verdict::Watching);
    CHECK(r.judge(whole, 4, kTickRate * 33) == Verdict::Fix);
}

TEST_CASE("drift: the list of what differs can't grow without end") {
    drift::Limits lim;
    lim.maxSuspects = 8;
    drift::Referee r(lim);
    for (std::uint32_t i = 1; i <= 100; ++i) r.judge({StateKind::Door, i, 0}, 1, 0);
    CHECK(r.suspects() <= 8);
}

namespace {
SessionConfig cfgOf(const char* name) {
    SessionConfig c;
    c.playerName = name;
    c.loadOrderHash = 7;
    return c;
}
}  // namespace

TEST_CASE("drift: a guest whose game disagrees with the host's is told, and only that guest") {
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    std::vector<StateEntry> aFixes, bFixes;
    std::vector<std::string> hostLog;
    SessionCallbacks hostCb, aCb, bCb;
    hostCb.onLog = [&](LogLevel, const std::string& t) {
        if (t.find("drift:") != std::string::npos) hostLog.push_back(t);
    };
    aCb.onStateFix = [&](const StateFix& f) { aFixes.insert(aFixes.end(), f.entries.begin(), f.entries.end()); };
    bCb.onStateFix = [&](const StateFix& f) { bFixes.insert(bFixes.end(), f.entries.begin(), f.entries.end()); };
    HostSession host(*hostNet, cfgOf("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfgOf("A"), aCb), b(*bNet, cfgOf("B"), bCb);
    Tick now = 0;
    auto pump = [&](int ticks = 3) {
        for (int i = 0; i < ticks; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    CHECK(a.sendStateCheck({door(0)}) == 0);  // not in a session yet
    a.join("host");
    b.join("host");
    pump();

    // What the session remembers is the host's word where its game says nothing: the host
    // opened a door, shot a barrel to stage 3 and B took a gun from the world.
    host.sendOpenState(kDoor, true);
    host.sendDestruction(kBarrel, 3);
    b.sendObjectGone(kGun);
    pump();

    // A's game missed all three; an actor and something made while playing the session
    // knows nothing about.
    const std::vector<StateEntry> aSees{door(0),
                                        {StateKind::Destruction, kBarrel, 0},
                                        {StateKind::Item, kGun, 1},
                                        {StateKind::Actor, kRaider, 1},
                                        {StateKind::Door, 0xFF000A11u, 1}};
    CHECK(a.sendStateCheck(aSees) == 4);  // the one made while playing has no id the host knows
    b.sendStateCheck({door(1)});          // B's game is right
    pump();
    CHECK(aFixes.empty());                // seen once: only watched
    pump(static_cast<int>(kTickRate) * 2);
    a.sendStateCheck(aSees);
    b.sendStateCheck({door(1)});
    pump();
    REQUIRE(aFixes.size() == 3);
    CHECK(std::count(aFixes.begin(), aFixes.end(), StateEntry{StateKind::Door, kDoor, 1}) == 1);
    CHECK(std::count(aFixes.begin(), aFixes.end(), StateEntry{StateKind::Destruction, kBarrel, 3}) == 1);
    CHECK(std::count(aFixes.begin(), aFixes.end(), StateEntry{StateKind::Item, kGun, 0}) == 1);
    CHECK(bFixes.empty());
    CHECK(host.driftStats().fixes == 3);
    CHECK(host.driftStats().unknown == 2);  // the raider, twice

    // A's game did as told: the next look agrees and the host notes it worked.
    a.sendStateCheck({door(1), {StateKind::Destruction, kBarrel, 3}});
    pump();
    CHECK(aFixes.size() == 3);
    CHECK(host.driftStats().settled == 2);
    CHECK(std::any_of(hostLog.begin(), hostLog.end(), [](const std::string& t) { return t.find("put right") != std::string::npos; }));
}

TEST_CASE("drift: the host's own game answers where it has the thing loaded") {
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    std::vector<StateEntry> fixes;
    std::vector<std::pair<PlayerId, StateCheck>> asked;
    SessionCallbacks hostCb, aCb;
    hostCb.onStateCheck = [&](PlayerId p, const StateCheck& c) { asked.emplace_back(p, c); };
    aCb.onStateFix = [&](const StateFix& f) { fixes.insert(fixes.end(), f.entries.begin(), f.entries.end()); };
    HostSession host(*hostNet, cfgOf("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfgOf("A"), aCb);
    Tick now = 0;
    auto pump = [&](int ticks = 3) {
        for (int i = 0; i < ticks; ++i) {
            ++now;
            host.update(now);
            a.update(now);
        }
    };
    a.join("host");
    pump();
    host.sendOpenState(kDoor, true);  // remembered as open...
    pump();

    // ...but the host's game has it shut again (a script shut it): the game's word counts.
    // The raider is dead in the host's game and alive in A's; the quest is two stages on.
    const std::vector<StateEntry> aSees{door(1), {StateKind::Actor, kRaider, 1}, {StateKind::QuestStage, kQuest, 10},
                                        {StateKind::QuestDone, kQuest, 0}};
    const std::vector<StateEntry> hostGame{door(0), {StateKind::Actor, kRaider, 0}, {StateKind::QuestStage, kQuest, 30},
                                           {StateKind::QuestDone, kQuest, 0}};
    // Nobody moved that quest on this session: how far the host is in it is its own save.
    a.sendStateCheck(aSees);
    pump();
    REQUIRE(asked.size() == 1);
    host.answerStateCheck(asked[0].first, asked[0].second, hostGame);
    pump(static_cast<int>(kTickRate) * 2);
    a.sendStateCheck(aSees);
    pump();
    host.answerStateCheck(asked[1].first, asked[1].second, hostGame);
    pump();
    CHECK(fixes.size() == 2);  // the door and the raider
    CHECK(std::count_if(fixes.begin(), fixes.end(), [](const StateEntry& e) { return e.kind == StateKind::QuestStage; }) == 0);
    fixes.clear();
    host.sendQuest(kQuest, QuestChange::Stage, 30);  // now it did, and A's game missed it
    pump(static_cast<int>(kTickRate) * 6);            // (long enough for the door and the raider to be told again)
    for (int round = 0; round < 2; ++round) {
        asked.clear();
        a.sendStateCheck(aSees);
        pump();
        REQUIRE(asked.size() == 1);
        CHECK(asked[0].first == a.playerId());
        CHECK(asked[0].second.entries == aSees);
        host.answerStateCheck(asked[0].first, asked[0].second, hostGame);
        pump(static_cast<int>(kTickRate) * 2);
    }
    CHECK(std::count(fixes.begin(), fixes.end(), door(0)) >= 1);
    CHECK(std::count(fixes.begin(), fixes.end(), StateEntry{StateKind::Actor, kRaider, 0}) >= 1);
    CHECK(std::count(fixes.begin(), fixes.end(), StateEntry{StateKind::QuestStage, kQuest, 30}) == 1);
    CHECK(std::count_if(fixes.begin(), fixes.end(), [](const StateEntry& e) { return e.kind == StateKind::QuestDone; }) == 0);

    // An answer for a guest that left meanwhile goes nowhere.
    a.leave();
    pump(static_cast<int>(kTickRate) * 12);
    CHECK(host.answerStateCheck(asked[0].first, asked[0].second, hostGame) == 0);
}

TEST_CASE("drift: the check and the fix survive the wire") {
    const StateCheck check{{{StateKind::Door, kDoor, 1}, {StateKind::QuestStage, kQuest, 65535}, {StateKind::Actor, kRaider, 0}}};
    const auto back = decode(encode(check));
    REQUIRE(back.has_value());
    CHECK((std::get<StateCheck>(*back) == check));
    const StateFix fix{{{StateKind::Item, kGun, 0}}};
    const auto fixBack = decode(encode(fix));
    REQUIRE(fixBack.has_value());
    CHECK((std::get<StateFix>(*fixBack) == fix));
    CHECK(isReliable(StateCheck{}));
    CHECK(isReliable(StateFix{}));
    // A kind this build doesn't know is refused, not guessed at.
    auto bytes = encode(check);
    bytes[2] = 99;
    CHECK(!decode(bytes).has_value());
}
