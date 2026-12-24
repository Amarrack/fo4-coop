#include <doctest/doctest.h>

#include <algorithm>
#include <limits>

#include "wp/session.h"

using namespace wp;

namespace {

SessionConfig cfg(const std::string& name, std::uint64_t hash = 7) {
    SessionConfig c;
    c.playerName = name;
    c.loadOrderHash = hash;
    return c;
}

struct World {
    std::shared_ptr<LoopbackHub> hub = makeLoopbackHub();
    std::unique_ptr<ITransport> hostNet = makeLoopbackTransport(hub);
    HostSession host{*hostNet, cfg("Host")};
    std::vector<std::unique_ptr<ITransport>> nets;
    std::vector<std::unique_ptr<ClientSession>> guests;
    Tick now = 0;

    World() { REQUIRE(host.start(27015)); }

    ClientSession& addGuest(const std::string& name, std::uint64_t hash = 7, SessionCallbacks cb = {}) {
        nets.push_back(makeLoopbackTransport(hub));
        guests.push_back(std::make_unique<ClientSession>(*nets.back(), cfg(name, hash), std::move(cb)));
        guests.back()->join("host");
        pump();
        return *guests.back();
    }

    void pump(int ticks = 3) {
        for (int i = 0; i < ticks; ++i) {
            ++now;
            host.update(now);
            for (auto& g : guests) g->update(now);
        }
    }
};

}  // namespace

TEST_CASE("guests join, get slots 1..3, and a fifth player is turned away") {
    World w;
    auto& a = w.addGuest("A");
    auto& b = w.addGuest("B");
    auto& c = w.addGuest("C");
    CHECK(a.state() == ClientSession::State::InSession);
    CHECK(a.playerId() == 1);
    CHECK(b.playerId() == 2);
    CHECK(c.playerId() == 3);
    CHECK(w.host.players().size() == 4);
    CHECK(a.players().size() == 4);  // A learned about B and C as they joined

    RejectReason why{};
    SessionCallbacks cb;
    cb.onRejected = [&](const Reject& r) { why = r.reason; };
    auto& d = w.addGuest("D", 7, cb);
    CHECK(d.state() == ClientSession::State::Rejected);
    CHECK((why == RejectReason::SessionFull));
}

TEST_CASE("a different load order is rejected with a reason") {
    World w;
    RejectReason why{};
    SessionCallbacks cb;
    cb.onRejected = [&](const Reject& r) { why = r.reason; };
    auto& g = w.addGuest("Modded", 999, cb);
    CHECK(g.state() == ClientSession::State::Rejected);
    CHECK((why == RejectReason::LoadOrderMismatch));
}

TEST_CASE("avatar snapshots reach other guests and the host") {
    World w;
    auto& a = w.addGuest("A");
    auto& b = w.addGuest("B");
    ActorState s;
    s.id = a.avatar();
    s.tick = w.now;
    s.pos = {100, 200, 300};
    CHECK(a.publish(s));
    w.pump();
    auto seen = b.sampleRemote(a.avatar(), s.tick);
    REQUIRE(seen);
    CHECK(seen->pos.y == doctest::Approx(200));
}

TEST_CASE("a guest cannot move an actor it does not own") {
    World w;
    auto& a = w.addGuest("A");
    ActorState fake;
    fake.id = a.avatar();
    // A modified client: raw transport, valid handshake, then a forged snapshot.
    auto raw = makeLoopbackTransport(w.hub);
    ConnId c = raw->connect("host");
    raw->send(c, encode(Hello{kProtocolVersion, "1.11.240", "0.1.0", 7, "Cheater"}), Channel::Reliable);
    w.pump();
    raw->send(c, encode(ActorSnapshot{fake}), Channel::Unreliable);
    w.pump();
    CHECK(w.host.droppedSnapshots() == 1);
    // And the honest client API refuses locally.
    auto& b = w.addGuest("B");
    CHECK_FALSE(b.publish(fake));
}

TEST_CASE("two guests grab the same item: first request wins") {
    World w;
    std::vector<InteractResult> results;
    SessionCallbacks cb;
    cb.onInteractResult = [&](const InteractResult& r) { results.push_back(r); };
    auto& a = w.addGuest("A", 7, cb);
    auto& b = w.addGuest("B", 7, cb);
    InteractRequest req;
    req.refForm = 0x0002C5A1;
    req.action = InteractAction::PickUp;
    a.requestInteract(req);
    b.requestInteract(req);
    w.pump();
    // Each guest sees both results (they are broadcast): 4 total, exactly 1 winner.
    int winners = 0;
    for (auto& r : results) winners += r.accepted ? 1 : 0;
    CHECK(results.size() == 4);
    CHECK(winners == 2);  // the same winning result, seen by both guests
    for (auto& r : results)
        if (r.accepted) CHECK(r.by == a.playerId());
}

TEST_CASE("NPC ownership handoff and return on disconnect") {
    World w;
    auto& a = w.addGuest("A");
    NetId raider = w.host.spawnNpc(0x0001A4F2);
    CHECK(w.host.transferOwnership(raider, a.playerId()));
    w.pump();
    CHECK(a.registry().isOwner(raider, a.playerId()));
    ActorState s;
    s.id = raider;
    CHECK(a.publish(s));

    a.leave();
    w.pump();
    CHECK(w.host.registry().isOwner(raider, kHostPlayer));
    CHECK(w.host.players().size() == 1);
}

TEST_CASE("hits are delivered to the target's owner") {
    World w;
    std::vector<HitEvent> aHits;
    SessionCallbacks cb;
    cb.onHit = [&](const HitEvent& h) { aHits.push_back(h); };
    auto& a = w.addGuest("A", 7, cb);
    auto& b = w.addGuest("B");
    HitEvent hit{b.avatar(), a.avatar(), 0x0000DF42, 2, 25.0f};
    b.sendHit(hit);
    // Spoofed: B claims A's avatar shot A. Host drops it.
    b.sendHit(HitEvent{a.avatar(), a.avatar(), 0, 0, 999.0f});
    w.pump();
    REQUIRE(aHits.size() == 1);
    CHECK(aHits[0].damage == doctest::Approx(25.0f));
}

TEST_CASE("a guest whose connection vanishes is removed") {
    World w;
    auto& a = w.addGuest("A");
    (void)a;
    w.guests.clear();  // guest stops updating, without saying goodbye...
    w.nets.clear();    // ...and its connection vanishes
    w.pump(5);
    CHECK(w.host.players().size() == 1);
}

TEST_CASE("both sides list the other players' avatars and can sample them") {
    World w;
    auto& a = w.addGuest("A");
    auto& b = w.addGuest("B");
    CHECK(w.host.remoteAvatars().size() == 2);
    auto aSees = a.remoteAvatars();
    CHECK(aSees.size() == 2);  // host + B
    CHECK(std::find(aSees.begin(), aSees.end(), b.avatar()) != aSees.end());

    ActorState s;
    s.id = a.avatar();
    s.tick = w.now;
    s.pos = {1, 2, 3};
    a.publish(s);
    w.pump();
    auto onHost = w.host.sampleRemote(a.avatar(), s.tick);
    REQUIRE(onHost);
    CHECK(onHost->pos.z == doctest::Approx(3));

    a.leave();
    w.pump();
    CHECK(w.host.remoteAvatars().size() == 1);
    CHECK_FALSE(w.host.sampleRemote(a.avatar(), s.tick));
    CHECK(b.remoteAvatars().size() == 1);
}

TEST_CASE("guests learn the host's difficulty when they join") {
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    auto hostCfg = cfg("Host");
    hostCfg.difficulty = kDifficultySurvival;
    HostSession host{*hostNet, hostCfg};
    REQUIRE(host.start(27015));

    auto guestNet = makeLoopbackTransport(hub);
    auto guestCfg = cfg("A");
    guestCfg.difficulty = 0;  // the guest's own Very Easy setting must not matter
    ClientSession guest{*guestNet, guestCfg};
    CHECK(guest.hostDifficulty() == kDifficultyNormal);  // unknown until welcomed
    guest.join("host");
    for (Tick t = 1; t <= 3; ++t) { host.update(t); guest.update(t); }

    REQUIRE(guest.state() == ClientSession::State::InSession);
    CHECK(guest.hostDifficulty() == kDifficultySurvival);
}

TEST_CASE("a session survives 150 ms of lag, jitter and 20% packet loss") {
    double clockMs = 0;
    auto nowMs = [&clockMs] { return clockMs; };
    auto hub = makeLoopbackHub();
    Impairment bad{150, 50, 20, 42};
    auto hostNet = makeImpairedTransport(makeLoopbackTransport(hub), bad, nowMs);
    HostSession host{*hostNet, cfg("Host")};
    REQUIRE(host.start(27015));
    auto guestNet = makeImpairedTransport(makeLoopbackTransport(hub), bad, nowMs);
    ClientSession guest{*guestNet, cfg("A")};
    guest.join("host");

    // A host walking in a straight line at 300 units/s, sampled by the guest every tick.
    double worstError = 0;
    int samples = 0;
    for (Tick t = 1; t <= 300; ++t) {
        clockMs = t * 1000.0 / kTickRate;
        ActorState s;
        s.id = host.avatar();
        s.tick = t;
        s.pos = {300.f * t / kTickRate, 0, 0};
        s.vel = {300.f, 0, 0};
        host.publish(s);
        host.update(t);
        guest.update(t);
        if (t > 90) {  // after the handshake and the delay estimate settle
            auto seen = guest.sampleRemoteNow(host.avatar(), t);
            REQUIRE(seen);
            // The guest draws the past; compare with where the host was at that moment.
            const double truth = 300.0 * seen->tick / kTickRate;
            worstError = std::max(worstError, std::abs(seen->pos.x - truth));
            ++samples;
        }
    }
    CHECK(guest.state() == ClientSession::State::InSession);
    CHECK(samples == 210);
    CHECK(worstError < 30.0);  // under half a metre off its own timeline
}

TEST_CASE("gear and looks reach everyone, including players who join later") {
    World w;
    auto& a = w.addGuest("A");
    Equipment gear;
    gear.items.push_back({0x0001EED7, {0x0004F21D}});
    CHECK(a.publishEquipment(gear));
    Appearance look;
    look.female = true;
    look.headParts = {0x10, 0x11};
    CHECK(a.publishAppearance(look));
    w.pump();

    REQUIRE(w.host.equipmentOf(a.avatar()));
    CHECK(w.host.equipmentOf(a.avatar())->items.size() == 1);
    REQUIRE(w.host.appearanceOf(a.avatar()));
    CHECK(w.host.appearanceOf(a.avatar())->female);

    Equipment hostGear;
    hostGear.items.push_back({0x00021B3B, {}});
    w.host.publishEquipment(hostGear);
    w.pump();

    auto& b = w.addGuest("B");  // joins after both published
    w.pump();
    REQUIRE(b.equipmentOf(a.avatar()));
    CHECK(b.equipmentOf(a.avatar())->items[0].mods.size() == 1);
    REQUIRE(b.appearanceOf(a.avatar()));
    CHECK(b.appearanceOf(a.avatar())->headParts.size() == 2);
    REQUIRE(b.equipmentOf(w.host.avatar()));
    REQUIRE(a.equipmentOf(w.host.avatar()));

    // A changed outfit replaces the old one, with a higher revision.
    const auto rev = b.equipmentOf(a.avatar())->revision;
    gear.items.push_back({0x00012E46, {}});
    a.publishEquipment(gear);
    w.pump();
    CHECK(b.equipmentOf(a.avatar())->items.size() == 2);
    CHECK(b.equipmentOf(a.avatar())->revision > rev);
}

TEST_CASE("a guest can't change another player's gear") {
    World w;
    auto& a = w.addGuest("A");
    auto& b = w.addGuest("B");
    // A modified client sends gear for B's avatar.
    Equipment forged;
    forged.avatar = b.avatar();
    forged.items.push_back({0xDEAD, {}});
    auto raw = makeLoopbackTransport(w.hub);
    ConnId c = raw->connect("host");
    raw->send(c, encode(Hello{kProtocolVersion, "1.11.240", "0.1.0", 7, "Cheater"}), Channel::Reliable);
    w.pump();
    raw->send(c, encode(forged), Channel::Reliable);
    w.pump();
    CHECK(w.host.equipmentOf(b.avatar()) == nullptr);
    CHECK(a.equipmentOf(b.avatar()) == nullptr);
}

TEST_CASE("a host takes guests from two transports at once (Steam and direct IP)") {
    auto steamHub = makeLoopbackHub();
    auto ipHub = makeLoopbackHub();
    std::vector<TransportRoute> routes;
    routes.push_back({"steam:", makeLoopbackTransport(steamHub)});
    routes.push_back({"", makeLoopbackTransport(ipHub)});
    auto hostNet = makeMultiTransport(std::move(routes));
    HostSession host{*hostNet, cfg("Host")};
    REQUIRE(host.start(27015));

    auto aNet = makeLoopbackTransport(steamHub);
    auto bNet = makeLoopbackTransport(ipHub);
    ClientSession a{*aNet, cfg("A")};
    ClientSession b{*bNet, cfg("B")};
    a.join("host");
    b.join("host");
    for (Tick t = 1; t <= 5; ++t) { host.update(t); a.update(t); b.update(t); }

    CHECK(a.state() == ClientSession::State::InSession);
    CHECK(b.state() == ClientSession::State::InSession);
    CHECK(host.players().size() == 3);

    // One leaving doesn't disturb the other.
    a.leave();
    for (Tick t = 6; t <= 10; ++t) { host.update(t); b.update(t); }
    CHECK(host.players().size() == 2);
    CHECK(b.state() == ClientSession::State::InSession);
}

TEST_CASE("animation events reach everyone except their sender, in order") {
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    std::vector<std::string> hostSaw, aSaw, bSaw;
    SessionCallbacks hostCb;
    hostCb.onAnimEvent = [&](const AnimEvent& e) { hostSaw.push_back(e.name); };
    HostSession host{*hostNet, cfg("Host"), hostCb};
    REQUIRE(host.start(27015));

    auto aNet = makeLoopbackTransport(hub);
    auto bNet = makeLoopbackTransport(hub);
    SessionCallbacks aCb, bCb;
    aCb.onAnimEvent = [&](const AnimEvent& e) { aSaw.push_back(e.name); };
    bCb.onAnimEvent = [&](const AnimEvent& e) { bSaw.push_back(e.name); };
    ClientSession a{*aNet, cfg("A"), aCb};
    ClientSession b{*bNet, cfg("B"), bCb};
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    a.join("host");
    pump();
    b.join("host");
    pump();

    // A guest's own avatar: the host and the other guest replay it, the sender doesn't.
    CHECK(a.sendAnimEvent(a.avatar(), "JumpStart"));
    CHECK(a.sendAnimEvent(a.avatar(), "JumpLand"));
    pump();
    CHECK(hostSaw == std::vector<std::string>{"JumpStart", "JumpLand"});
    CHECK(bSaw == std::vector<std::string>{"JumpStart", "JumpLand"});
    CHECK(aSaw.empty());

    // The host's own avatar reaches both guests.
    CHECK(host.sendAnimEvent(host.avatar(), "weaponDraw"));
    pump();
    CHECK(aSaw == std::vector<std::string>{"weaponDraw"});
    CHECK(bSaw.size() == 3);

    // Nobody animates an actor they don't own, and empty names go nowhere.
    CHECK_FALSE(a.sendAnimEvent(b.avatar(), "attackStart"));
    CHECK_FALSE(host.sendAnimEvent(a.avatar(), "attackStart"));
    CHECK_FALSE(a.sendAnimEvent(a.avatar(), ""));
    auto raw = makeLoopbackTransport(hub);
    ConnId c = raw->connect("host");
    raw->send(c, encode(Hello{kProtocolVersion, "1.11.240", "0.1.0", 7, "Cheater"}), Channel::Reliable);
    pump();
    raw->send(c, encode(AnimEvent{b.avatar(), "attackStart"}), Channel::Reliable);
    pump();
    CHECK(hostSaw.size() == 2);
    CHECK(aSaw.size() == 1);

    // Round trip, and an over-long name is cut on the way out.
    const auto msg = decode(encode(AnimEvent{7, std::string(100, 'x')}));
    REQUIRE(msg);
    CHECK(std::get<AnimEvent>(*msg).name.size() == kMaxAnimEventName);
    CHECK(isReliable(AnimEvent{1, "x"}));
}

TEST_CASE("the host's sky and clock reach every guest, also one who joins later") {
    std::vector<WorldState> aWorld, bWorld;
    SessionCallbacks aCb, bCb;
    aCb.onWorld = [&](const WorldState& s) { aWorld.push_back(s); };
    bCb.onWorld = [&](const WorldState& s) { bWorld.push_back(s); };

    World w;
    w.addGuest("A", 7, aCb);
    w.host.sendWorld(WorldState{0x0012A18Eu, 13.5f, 20.f});
    w.pump();
    REQUIRE(aWorld.size() == 1);
    CHECK(aWorld[0] == WorldState{0x0012A18Eu, 13.5f, 20.f});

    w.host.sendWorld(WorldState{0x001CA7E4u, 13.75f, 20.f});
    w.addGuest("B", 7, bCb);
    w.pump();
    REQUIRE(aWorld.size() == 2);
    REQUIRE(bWorld.size() == 1);
    CHECK(bWorld[0].weather == 0x001CA7E4u);
    CHECK(isReliable(WorldState{}));
}

TEST_CASE("the host's NPCs: announced to guests, also to late joiners, and taken back") {
    std::vector<NpcSpawn> aSpawned, bSpawned;
    std::vector<NetId> aGone;
    std::vector<std::string> aEvents;
    SessionCallbacks aCb, bCb;
    aCb.onNpcSpawn = [&](const NpcSpawn& n) { aSpawned.push_back(n); };
    aCb.onNpcGone = [&](NetId id) { aGone.push_back(id); };
    aCb.onAnimEvent = [&](const AnimEvent& e) { aEvents.push_back(e.name); };
    bCb.onNpcSpawn = [&](const NpcSpawn& n) { bSpawned.push_back(n); };

    World w;
    auto& a = w.addGuest("A", 7, aCb);
    const NetId codsworth = w.host.trackNpc(0x0001CA7Du, 0x00023F1Cu);
    CHECK(w.host.trackNpc(0x0001CA7Du, 0x00023F1Cu) == codsworth);  // once per reference
    const NetId raider = w.host.trackNpc(0x000ABCDEu, 0);
    w.pump();
    REQUIRE(aSpawned.size() == 2);
    CHECK(aSpawned[0].id == codsworth);
    CHECK(aSpawned[0].refForm == 0x0001CA7Du);
    CHECK(aSpawned[0].baseForm == 0x00023F1Cu);
    const auto* e = a.registry().find(codsworth);
    REQUIRE(e);
    CHECK(e->kind == EntityKind::Npc);
    CHECK(e->owner == kHostPlayer);
    CHECK(e->formId == 0x0001CA7Du);

    // Its state and its animation events travel like an avatar's.
    ActorState s;
    s.id = codsworth;
    s.pos = {100, 200, 300};
    s.flags = ActorFlags::kDead;
    for (int i = 0; i < 4; ++i) {
        s.tick = w.now + 1;
        w.host.publish(s);
        w.pump(1);
    }
    const auto seen = a.sampleRemoteNow(codsworth, w.now);
    REQUIRE(seen);
    CHECK(seen->pos.x == doctest::Approx(100));
    CHECK((seen->flags & ActorFlags::kDead) != 0);
    // The newest word about it, as sent (acted on at once: a death).
    s.tick = w.now + 1;
    s.flags = ActorFlags::kDead | ActorFlags::kPartyKill;
    s.health = 0.25f;
    w.host.publish(s);
    w.pump(1);
    const auto newest = a.newestRemote(codsworth);
    REQUIRE(newest);
    CHECK((newest->flags & ActorFlags::kPartyKill) != 0);
    CHECK(newest->health == doctest::Approx(0.25f).epsilon(0.02));  // health travels as one byte
    CHECK_FALSE(a.newestRemote(static_cast<NetId>(60000)));
    CHECK(w.host.sendAnimEvent(codsworth, "moveStart"));
    w.pump();
    CHECK(aEvents == std::vector<std::string>{"moveStart"});

    // A guest can't speak for the host's NPC.
    CHECK_FALSE(a.publish(s));
    CHECK_FALSE(a.sendAnimEvent(codsworth, "attackStart"));

    // Someone who joins later is told about every NPC being mirrored.
    w.addGuest("B", 7, bCb);
    CHECK(bSpawned.size() == 2);

    // The host stops sending one: guests drop it, a later joiner never hears of it.
    CHECK(w.host.untrackNpc(raider));
    CHECK_FALSE(w.host.untrackNpc(raider));
    CHECK_FALSE(w.host.untrackNpc(w.host.avatar()));
    w.pump();
    REQUIRE(aGone.size() == 1);
    CHECK(aGone[0] == raider);
    CHECK(a.registry().find(raider) == nullptr);
    CHECK_FALSE(a.sampleRemoteNow(raider, w.now));
    std::vector<NpcSpawn> cSpawned;
    SessionCallbacks cCb;
    cCb.onNpcSpawn = [&](const NpcSpawn& n) { cSpawned.push_back(n); };
    w.addGuest("C", 7, cCb);
    REQUIRE(cSpawned.size() == 1);
    CHECK(cSpawned[0].id == codsworth);
}

TEST_CASE("many states in few packets, and a lost packet loses nothing") {
    std::vector<ActorState> seen;
    SessionCallbacks cb;
    cb.onActorState = [&](const ActorState& s) { seen.push_back(s); };
    World w;
    auto& a = w.addGuest("A", 7, cb);
    std::vector<NetId> ids;
    for (std::uint32_t i = 0; i < 50; ++i) ids.push_back(w.host.trackNpc(0x1000u + i, 0));
    w.pump();
    seen.clear();

    const auto states = [&](Tick tick) {
        std::vector<ActorState> out;
        for (const NetId id : ids) {
            ActorState s;
            s.id = id;
            s.tick = tick;
            s.pos = {static_cast<float>(tick), 0, 0};
            out.push_back(s);
        }
        return out;
    };
    // 50 actors, 20 states to a packet. The first round has nothing to repeat.
    CHECK(w.host.publishMany(states(10)) == 3);
    w.pump(1);
    CHECK(seen.size() == 50);
    // Every packet of the next round is lost ...
    setLoopbackUnreliableDrop(*w.hub, 1);
    CHECK(w.host.publishMany(states(11)) == 5);  // each state now travels with the one before
    w.pump(1);
    CHECK(seen.size() == 50);
    // ... and the round after brings it along: nothing is missing, nothing comes twice.
    setLoopbackUnreliableDrop(*w.hub, 0);
    w.host.publishMany(states(12));
    w.pump(1);
    CHECK(seen.size() == 150);
    int t11 = 0, t12 = 0;
    for (const auto& s : seen) {
        t11 += s.tick == 11;
        t12 += s.tick == 12;
    }
    CHECK(t11 == 50);
    CHECK(t12 == 50);
    CHECK(a.sampleRemote(ids[7], 11.0)->pos.x == doctest::Approx(11));

    // A guest's own states take the same road, through the host to the other guest.
    std::vector<ActorState> bSeen;
    SessionCallbacks bCb;
    bCb.onActorState = [&](const ActorState& s) { bSeen.push_back(s); };
    w.addGuest("B", 7, bCb);
    bSeen.clear();
    ActorState mine;
    mine.id = a.avatar();
    mine.tick = 20;
    setLoopbackUnreliableDrop(*w.hub, 1);
    CHECK(a.publishMany({mine}) == 1);
    w.pump(1);
    setLoopbackUnreliableDrop(*w.hub, 0);
    mine.tick = 21;
    a.publishMany({mine});
    w.pump(2);
    int fromA = 0;
    for (const auto& s : bSeen) fromA += s.id == a.avatar();
    CHECK(fromA == 2);
    // States of an actor we don't own are left out.
    ActorState theirs;
    theirs.id = ids[0];
    CHECK(a.publishMany({theirs}) == 0);
}

TEST_CASE("animation events: stamped, repeated at once, and played once") {
    std::vector<AnimEvent> hostSaw, bSaw;
    SessionCallbacks hostCb, bCb;
    bCb.onAnimEvent = [&](const AnimEvent& e) { bSaw.push_back(e); };
    std::shared_ptr<LoopbackHub> hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    hostCb.onAnimEvent = [&](const AnimEvent& e) { hostSaw.push_back(e); };
    HostSession host{*hostNet, cfg("Host"), hostCb};
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub);
    auto bNet = makeLoopbackTransport(hub);
    ClientSession a{*aNet, cfg("A")};
    ClientSession b{*bNet, cfg("B"), bCb};
    Tick now = 0;
    const auto pump = [&](int n = 3) {
        for (int i = 0; i < n; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    a.join("host");
    pump();
    b.join("host");
    pump();
    REQUIRE(a.state() == ClientSession::State::InSession);

    CHECK(a.sendAnimEvent(a.avatar(), "attackStart", 77));
    CHECK(a.sendAnimEvent(a.avatar(), "attackRelease"));
    pump(5);
    // The reliable one and its unreliable copies all arrive; each event is acted on once.
    REQUIRE(hostSaw.size() == 2);
    REQUIRE(bSaw.size() == 2);
    CHECK(bSaw[0].name == "attackStart");
    CHECK(bSaw[0].tick == 77);
    CHECK(bSaw[1].name == "attackRelease");
    CHECK(bSaw[1].tick > 0);           // stamped with the sender's clock
    CHECK(bSaw[0].seq != bSaw[1].seq);

    // The host's own events too.
    std::vector<AnimEvent> aSaw;
    CHECK(host.sendAnimEvent(host.avatar(), "JumpUp"));
    pump(5);
    CHECK(bSaw.size() == 3);
    CHECK(bSaw[2].name == "JumpUp");

    // The copy travels unreliably, the original reliably; the stamp survives the wire.
    AnimEvent e{5, "x", 123, 9};
    CHECK(isReliable(e));
    e.fast = true;
    CHECK_FALSE(isReliable(e));
    const auto back = decode(encode(e));
    REQUIRE(back);
    CHECK(std::get<AnimEvent>(*back).tick == 123);
    CHECK(std::get<AnimEvent>(*back).seq == 9);
}

TEST_CASE("an event is due when the movement shown reaches its moment") {
    World w;
    auto& a = w.addGuest("A");
    ActorState s;
    s.id = w.host.avatar();
    CHECK_FALSE(a.playbackTick(s.id, 5.0));  // nothing known yet
    for (Tick t = 1; t <= 30; ++t) {
        s.tick = t;
        w.host.publishMany({s});
        w.pump(1);
    }
    const auto shown = a.playbackTick(s.id, static_cast<double>(w.now));
    REQUIRE(shown);
    // Two ticks behind what arrived (the playback delay on a steady link), give or take.
    CHECK(*shown < 30.0);
    CHECK(*shown > 24.0);
    // A smaller delay shows it closer to now.
    SnapshotBuffer::setDelay(1.0, 2.0, 20.0);
    const auto closer = a.playbackTick(s.id, static_cast<double>(w.now));
    CHECK(*closer == doctest::Approx(*shown + 1.0));
    SnapshotBuffer::setDelay(2.0, 2.0, 20.0);
}

TEST_CASE("loose objects: moves, rest and gone reach everyone, owned by whoever sent them") {
    struct Got {
        std::vector<ObjectState> moves, rest;
        std::vector<ObjectGone>  gone;
    };
    Got hostGot, aGot, bGot;
    const auto wire = [](Got& g) {
        SessionCallbacks cb;
        cb.onObjects = [&g](const std::vector<ObjectState>& o, bool rest) {
            auto& into = rest ? g.rest : g.moves;
            into.insert(into.end(), o.begin(), o.end());
        };
        cb.onObjectGone = [&g](const ObjectGone& o) { g.gone.push_back(o); };
        return cb;
    };
    std::shared_ptr<LoopbackHub> hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    HostSession host{*hostNet, cfg("Host"), wire(hostGot)};
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub);
    auto bNet = makeLoopbackTransport(hub);
    ClientSession a{*aNet, cfg("A"), wire(aGot)};
    ClientSession b{*bNet, cfg("B"), wire(bGot)};
    Tick now = 0;
    const auto pump = [&](int n = 3) {
        for (int i = 0; i < n; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    a.join("host");
    pump();
    b.join("host");
    pump();

    ObjectState can;
    can.ref = 0x000A1234u;
    can.base = 0x0001F8C5u;
    can.pos = {100, -200, 30.5f};
    can.angle = {0.5f, -0.25f, 3.0f};
    can.vel = {120, 0, -300};
    can.count = 50;
    host.sendObjects({can}, false);
    pump();
    REQUIRE(aGot.moves.size() == 1);
    REQUIRE(bGot.moves.size() == 1);
    CHECK(aGot.moves[0].owner == kHostPlayer);
    CHECK(aGot.moves[0].ref == can.ref);
    CHECK(aGot.moves[0].base == can.base);
    CHECK(aGot.moves[0].pos.z == doctest::Approx(30.5f));
    CHECK(aGot.moves[0].angle.x == doctest::Approx(0.5f).epsilon(0.01));
    CHECK(aGot.moves[0].angle.y == doctest::Approx(6.2832f - 0.25f).epsilon(0.01));  // wrapped into 0..2pi
    CHECK(aGot.moves[0].vel.z == doctest::Approx(-300).epsilon(0.01));
    CHECK(aGot.moves[0].count == 50);  // a dropped pile keeps its size
    CHECK(aGot.moves[0].itemOf == kNoPlayer);

    // The host moves its copy of guest A's dropped item: it names A's item, so nobody
    // takes it for a new item of the host's.
    ObjectState theirs = can;
    theirs.ref = 0xFF001343u;
    theirs.itemOf = a.playerId();
    aGot.moves.clear();
    bGot.moves.clear();
    host.sendObjects({theirs}, false);
    pump();
    REQUIRE(aGot.moves.size() == 1);
    CHECK(aGot.moves[0].owner == kHostPlayer);
    CHECK(aGot.moves[0].itemOf == a.playerId());
    CHECK(aGot.moves[0].ref == 0xFF001343u);
    REQUIRE(bGot.moves.size() == 1);
    CHECK(bGot.moves[0].itemOf == a.playerId());

    // A guest's object: the host hears it, stamps the owner, and passes it on.
    can.owner = 3;  // whatever a guest claims
    a.sendObjects({can}, true);
    pump();
    REQUIRE(hostGot.rest.size() == 1);
    CHECK(hostGot.rest[0].owner == a.playerId());
    REQUIRE(bGot.rest.size() == 1);
    CHECK(bGot.rest[0].owner == a.playerId());
    CHECK(aGot.rest.empty());

    a.sendObjectGone(can.ref);
    b.sendObjectGone(0x77u, kHostPlayer);  // B picked up its copy of one of the host's
    pump();
    REQUIRE(hostGot.gone.size() == 2);
    CHECK(hostGot.gone[0].owner == a.playerId());
    CHECK(hostGot.gone[1].owner == kHostPlayer);
    CHECK(hostGot.gone[1].ref == 0x77u);
    CHECK(bGot.gone.size() == 1);
    CHECK(aGot.gone.size() == 1);

    // More objects than fit one packet are split, none lost.
    std::vector<ObjectState> many(70, can);
    for (std::size_t i = 0; i < many.size(); ++i) many[i].ref = static_cast<std::uint32_t>(i + 1);
    aGot.rest.clear();
    host.sendObjects(many, true);
    pump();
    CHECK(aGot.rest.size() == 70);
    CHECK(isReliable(ObjectRest{}));
    CHECK_FALSE(isReliable(ObjectMoves{}));
    CHECK_FALSE(isReliable(SnapshotBatch{}));
}

TEST_CASE("shots: numbered per shooter, sent twice, delivered once, only for one's own actors") {
    struct Got {
        std::vector<Shot>       shots;
        std::vector<ShotImpact> impacts;
    };
    Got hostGot, aGot, bGot;
    const auto wire = [](Got& g) {
        SessionCallbacks cb;
        cb.onShots = [&g](const std::vector<Shot>& s, const std::vector<ShotImpact>& h) {
            g.shots.insert(g.shots.end(), s.begin(), s.end());
            g.impacts.insert(g.impacts.end(), h.begin(), h.end());
        };
        return cb;
    };
    std::shared_ptr<LoopbackHub> hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    HostSession host{*hostNet, cfg("Host"), wire(hostGot)};
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub);
    auto bNet = makeLoopbackTransport(hub);
    ClientSession a{*aNet, cfg("A"), wire(aGot)};
    ClientSession b{*bNet, cfg("B"), wire(bGot)};
    Tick now = 0;
    const auto pump = [&](int n = 3) {
        for (int i = 0; i < n; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    a.join("host");
    pump();
    b.join("host");
    pump();

    // A fires twice; the second shot lands on something.
    Shot one;
    one.shooter = a.avatar();
    one.weapon = 0x00024F55u;
    one.ammo = 0x0001F66Bu;
    one.projectile = 0x0001F66Cu;
    one.origin = {1200.5f, -340.25f, 96.0f};
    one.dir = {0.6f, -0.8f, 0.0f};
    one.speed = 12000.0f;
    Shot two = one;
    two.dir = {0.0f, 0.0f, 1.0f};
    std::vector<Shot> fired{one, two};
    CHECK(a.sendShots(fired, {}) == 2);
    CHECK(fired[0].seq == 1);
    CHECK(fired[1].seq == 2);
    CHECK(fired[0].tick != 0);
    ShotImpact hit;
    hit.shooter = a.avatar();
    hit.seq = fired[1].seq;
    hit.target = 0x000A77F0u;
    hit.point = {1200.5f, -340.25f, 4000.0f};
    hit.normal = {0.0f, 0.0f, -1.0f};
    std::vector<Shot> none;
    CHECK(a.sendShots(none, {hit}) == 1);
    pump();

    // Everyone else has each of them once, although each travelled twice.
    for (const Got* g : {&hostGot, &bGot}) {
        REQUIRE(g->shots.size() == 2);
        CHECK(g->shots[0].seq == 1);
        CHECK(g->shots[0].weapon == one.weapon);
        CHECK(g->shots[0].ammo == one.ammo);
        CHECK(g->shots[0].projectile == one.projectile);
        CHECK(g->shots[0].origin == one.origin);
        CHECK(g->shots[0].speed == one.speed);
        CHECK(g->shots[0].dir.x == doctest::Approx(0.6f).epsilon(0.001));
        CHECK(g->shots[0].dir.y == doctest::Approx(-0.8f).epsilon(0.001));
        CHECK(g->shots[1].dir.z == doctest::Approx(1.0f).epsilon(0.001));
        REQUIRE(g->impacts.size() == 1);
        CHECK(g->impacts[0].seq == 2);
        CHECK(g->impacts[0].target == hit.target);
        CHECK(g->impacts[0].point == hit.point);
        CHECK(g->impacts[0].normal.z == doctest::Approx(-1.0f).epsilon(0.01));
    }
    CHECK(aGot.shots.empty());  // not back to the shooter

    // Nobody shoots as someone else.
    std::vector<Shot> forged{one};
    forged[0].shooter = b.avatar();
    CHECK(a.sendShots(forged, {}) == 0);
    CHECK(host.sendShots(forged, {}) == 0);
    auto raw = makeLoopbackTransport(hub);
    const auto c = raw->connect("host");
    raw->send(c, encode(Shots{{forged[0]}, {}}), Channel::Reliable);
    pump();
    CHECK(bGot.shots.size() == 2);
    CHECK(hostGot.shots.size() == 2);

    // The host's own character and its NPCs shoot too; their numbers are their own.
    Shot hostShot = one;
    hostShot.shooter = host.avatar();
    std::vector<Shot> hostFired{hostShot};
    CHECK(host.sendShots(hostFired, {}) == 1);
    CHECK(hostFired[0].seq == 1);
    pump();
    REQUIRE(aGot.shots.size() == 1);
    CHECK(aGot.shots[0].shooter == host.avatar());
    CHECK(bGot.shots.size() == 3);

    // On the wire: the first copy must arrive, the second may be lost.
    CHECK(isReliable(Shots{{one}, {}}));
    CHECK_FALSE(isReliable(Shots{{one}, {}, true}));
    Shots many;
    many.shots.assign(kMaxBatchShots + 5, one);
    const auto back = decode(encode(many));
    REQUIRE(back);
    CHECK(std::get<Shots>(*back).shots.size() == kMaxBatchShots);

    // More than fits one packet is split, nothing is dropped.
    std::vector<Shot> burst(kMaxBatchShots + 5, one);
    CHECK(a.sendShots(burst, {}) == kMaxBatchShots + 5);
    pump();
    CHECK(bGot.shots.size() == 3 + kMaxBatchShots + 5);
    CHECK(bGot.shots.back().seq == 2 + kMaxBatchShots + 5);
}

namespace {

// A host with its own callbacks and up to three guests, for the dying rules.
struct LifeWorld {
    std::shared_ptr<LoopbackHub> hub = makeLoopbackHub();
    std::unique_ptr<ITransport>  hostNet = makeLoopbackTransport(hub);
    int                          wipes = 0;
    std::vector<PlayerId>        gaveUp;
    std::vector<PlayerLife>      hostLife;
    std::vector<StimpakUsed>     hostStims;
    std::unique_ptr<HostSession> host;
    std::vector<std::unique_ptr<ITransport>>    nets;
    std::vector<std::unique_ptr<ClientSession>> guests;
    // What each guest heard.
    struct Heard {
        std::vector<PlayerLife>   life;
        std::vector<StimpakUsed>  stims;
        std::vector<PartyRespawn> respawns;
    };
    std::vector<std::unique_ptr<Heard>> heard;
    Tick now = 0;

    LifeWorld() {
        SessionCallbacks cb;
        cb.onWipe = [this] { ++wipes; };
        cb.onGiveUp = [this](PlayerId p) { gaveUp.push_back(p); };
        cb.onLife = [this](const PlayerLife& l) { hostLife.push_back(l); };
        cb.onStimpak = [this](const StimpakUsed& u) { hostStims.push_back(u); };
        host = std::make_unique<HostSession>(*hostNet, cfg("Host"), cb);
        REQUIRE(host->start(27015));
    }
    ClientSession& addGuest(const std::string& name) {
        heard.push_back(std::make_unique<Heard>());
        auto* h = heard.back().get();
        SessionCallbacks cb;
        cb.onLife = [h](const PlayerLife& l) { h->life.push_back(l); };
        cb.onStimpak = [h](const StimpakUsed& u) { h->stims.push_back(u); };
        cb.onRespawn = [h](const PartyRespawn& r) { h->respawns.push_back(r); };
        nets.push_back(makeLoopbackTransport(hub));
        guests.push_back(std::make_unique<ClientSession>(*nets.back(), cfg(name, 7), std::move(cb)));
        guests.back()->join("host");
        pump();
        return *guests.back();
    }
    void pump(int ticks = 3) {
        for (int i = 0; i < ticks; ++i) {
            ++now;
            host->update(now);
            for (auto& g : guests) g->update(now);
        }
    }
};

}  // namespace

TEST_CASE("dying: a downed player is known to everyone and a partner's stimpak gets them up") {
    LifeWorld w;
    auto& a = w.addGuest("A");
    auto& b = w.addGuest("B");
    const PlayerId ia = a.playerId(), ib = b.playerId();

    a.setLife(true);
    w.pump();
    CHECK(w.host->isDown(ia));
    REQUIRE(w.hostLife.size() == 1);
    CHECK(w.hostLife[0] == PlayerLife{ia, true});
    CHECK(w.heard[0]->life.empty());   // A knows about itself
    REQUIRE(w.heard[1]->life.size() == 1);
    CHECK(w.heard[1]->life[0] == PlayerLife{ia, true});
    CHECK(w.wipes == 0);

    // A can't help anyone while down, nobody can use a stimpak on themselves, and a
    // player who isn't there can't be helped.
    a.useStimpak(ib);
    b.useStimpak(ib);
    b.useStimpak(9);
    w.pump();
    CHECK(w.hostStims.empty());
    CHECK(w.host->isDown(ia));

    b.useStimpak(ia);
    w.pump();
    CHECK(!w.host->isDown(ia));
    REQUIRE(w.hostStims.size() == 1);
    CHECK(w.hostStims[0] == StimpakUsed{ia, ib, true});
    // The one who pays and the one who gets up both hear it.
    REQUIRE(w.heard[0]->stims.size() == 1);
    REQUIRE(w.heard[1]->stims.size() == 1);
    CHECK(w.heard[0]->stims[0] == StimpakUsed{ia, ib, true});

    // On a player who is up, a stimpak only heals. The host can give one too.
    CHECK(w.host->useStimpak(ib));
    w.pump();
    REQUIRE(w.heard[1]->stims.size() == 2);
    CHECK(w.heard[1]->stims[1] == StimpakUsed{ib, kHostPlayer, false});
    CHECK(!w.host->useStimpak(kHostPlayer));
}

TEST_CASE("dying: the host can go down too, and a late joiner is told who is down") {
    LifeWorld w;
    auto& a = w.addGuest("A");
    w.host->setLife(true);
    w.host->setLife(true);   // said twice: told once
    w.pump();
    REQUIRE(w.heard[0]->life.size() == 1);
    CHECK(w.heard[0]->life[0] == PlayerLife{kHostPlayer, true});
    CHECK(w.wipes == 0);

    w.addGuest("B");
    REQUIRE(w.heard[1]->life.size() == 1);
    CHECK(w.heard[1]->life[0] == PlayerLife{kHostPlayer, true});

    a.useStimpak(kHostPlayer);
    w.pump();
    CHECK(!w.host->isDown(kHostPlayer));
    REQUIRE(w.hostStims.size() == 1);
    CHECK(w.hostStims[0].revived);

    // Up again by itself (a save was loaded): told as well.
    w.host->setLife(true);
    w.host->setLife(false);
    w.pump();
    CHECK(w.heard[0]->life.back() == PlayerLife{kHostPlayer, false});
}

TEST_CASE("dying: when every player is down the party respawns together, once") {
    LifeWorld w;
    auto& a = w.addGuest("A");
    auto& b = w.addGuest("B");
    w.host->setLife(true);
    a.setLife(true);
    w.pump();
    CHECK(w.wipes == 0);   // B still stands
    b.setLife(true);
    w.pump();
    CHECK(w.wipes == 1);
    w.pump(10);
    CHECK(w.wipes == 1);   // asked once

    const auto sent = w.host->respawn(kNoPlayer, 0x000250FEu);
    CHECK(sent.number == 1);
    w.pump();
    REQUIRE(w.heard[0]->respawns.size() == 1);
    REQUIRE(w.heard[1]->respawns.size() == 1);
    CHECK(w.heard[0]->respawns[0] == PartyRespawn{kNoPlayer, 0x000250FEu, 1});
    CHECK(!w.host->isDown(kHostPlayer));
    CHECK(!w.host->isDown(a.playerId()));
    CHECK(!w.host->isDown(b.playerId()));

    // A second wipe is asked for again.
    w.host->setLife(true);
    a.setLife(true);
    b.setLife(true);
    w.pump();
    CHECK(w.wipes == 2);
}

TEST_CASE("dying: the last one standing leaving is a wipe, and a downed player can give up alone") {
    LifeWorld w;
    auto& a = w.addGuest("A");
    auto& b = w.addGuest("B");
    const PlayerId ia = a.playerId();

    // Giving up only counts for a player who is down.
    a.giveUp();
    w.pump();
    CHECK(w.gaveUp.empty());
    a.setLife(true);
    a.giveUp();
    w.pump();
    REQUIRE(w.gaveUp.size() == 1);
    CHECK(w.gaveUp[0] == ia);
    const auto sent = w.host->respawn(ia, 0x0006F5C5u);
    w.pump();
    CHECK(!w.host->isDown(ia));
    REQUIRE(w.heard[1]->respawns.size() == 1);
    CHECK(w.heard[1]->respawns[0] == sent);   // B hears that A went, and that A is up
    CHECK(sent.player == ia);

    w.host->setLife(true);
    a.setLife(true);
    w.pump();
    CHECK(w.wipes == 0);
    b.leave();
    w.pump();
    CHECK(w.wipes == 1);
}

TEST_CASE("dying: the messages round-trip and must arrive") {
    const auto life = decode(encode(PlayerLife{2, true}));
    REQUIRE(life);
    CHECK(std::get<PlayerLife>(*life) == PlayerLife{2, true});
    const auto req = decode(encode(StimpakRequest{3}));
    REQUIRE(req);
    CHECK(std::get<StimpakRequest>(*req).target == 3);
    const auto used = decode(encode(StimpakUsed{1, 0, true}));
    REQUIRE(used);
    CHECK(std::get<StimpakUsed>(*used) == StimpakUsed{1, 0, true});
    REQUIRE(decode(encode(RespawnRequest{})));
    CHECK(std::holds_alternative<RespawnRequest>(*decode(encode(RespawnRequest{}))));
    const auto re = decode(encode(PartyRespawn{kNoPlayer, 0x000250FEu, 7}));
    REQUIRE(re);
    CHECK(std::get<PartyRespawn>(*re) == PartyRespawn{kNoPlayer, 0x000250FEu, 7});
    CHECK(isReliable(PlayerLife{}));
    CHECK(isReliable(StimpakRequest{}));
    CHECK(isReliable(StimpakUsed{}));
    CHECK(isReliable(RespawnRequest{}));
    CHECK(isReliable(PartyRespawn{}));
}

TEST_CASE("areas: everyone knows which part of the world each player is in, also who joins later") {
    std::vector<PlayerArea> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onArea = [&](const PlayerArea& p) { hostHeard.push_back(p); };
    aCb.onArea = [&](const PlayerArea& p) { aHeard.push_back(p); };
    bCb.onArea = [&](const PlayerArea& p) { bHeard.push_back(p); };
    cCb.onArea = [&](const PlayerArea& p) { cHeard.push_back(p); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    host.setArea(0x0000003Cu);          // outdoors, the Commonwealth
    host.setArea(0x0000003Cu);          // said twice: told once
    a.setArea(0x000A36EAu);             // a cellar
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK(hostHeard[0] == PlayerArea{a.playerId(), 0x000A36EAu});
    REQUIRE(aHeard.size() == 1);        // A hears the host, not itself
    CHECK(aHeard[0] == PlayerArea{kHostPlayer, 0x0000003Cu});
    REQUIRE(bHeard.size() == 2);
    CHECK(std::count(bHeard.begin(), bHeard.end(), PlayerArea{kHostPlayer, 0x0000003Cu}) == 1);
    CHECK(std::count(bHeard.begin(), bHeard.end(), PlayerArea{a.playerId(), 0x000A36EAu}) == 1);

    c.join("host");
    pump();
    REQUIRE(cHeard.size() == 2);        // the late joiner gets both
    CHECK(std::count(cHeard.begin(), cHeard.end(), PlayerArea{a.playerId(), 0x000A36EAu}) == 1);

    const auto msg = decode(encode(PlayerArea{2, 0x000A36EAu}));
    REQUIRE(msg);
    CHECK(std::get<PlayerArea>(*msg) == PlayerArea{2, 0x000A36EAu});
    CHECK(isReliable(PlayerArea{}));
}

TEST_CASE("joining: a host that never answers ends the wait with a reason") {
    auto hub = makeLoopbackHub();
    auto net = makeLoopbackTransport(hub);
    // Nobody listens on the other side: the Hello goes nowhere.
    auto quiet = makeLoopbackTransport(hub);
    REQUIRE(quiet->listen(27015));
    ClientSession guest(*net, cfg("Ann"));
    REQUIRE(guest.join("host"));
    Tick now = 0;
    for (int i = 0; i < kTickRate * 19; ++i) guest.update(++now);
    CHECK(guest.state() == ClientSession::State::Connecting);
    CHECK(guest.failure().empty());
    for (int i = 0; i < kTickRate * 2; ++i) guest.update(++now);
    CHECK(guest.state() == ClientSession::State::Disconnected);
    CHECK(guest.failure() == "the host did not answer");
}

TEST_CASE("joining: the host hears who was turned away and why") {
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    std::string who;
    std::optional<Reject> why;
    SessionCallbacks cb;
    cb.onRefused = [&](const std::string& name, const Reject& r) {
        who = name;
        why = r;
    };
    HostSession host(*hostNet, cfg("Host"), cb);
    REQUIRE(host.start(27015));
    auto net = makeLoopbackTransport(hub);
    std::optional<Reject> heard;
    SessionCallbacks gcb;
    gcb.onRejected = [&](const Reject& r) { heard = r; };
    ClientSession guest(*net, cfg("Ann", 99), gcb);   // another load order
    REQUIRE(guest.join("host"));
    for (Tick now = 1; now <= 5; ++now) {
        host.update(now);
        guest.update(now);
    }
    CHECK(who == "Ann");
    REQUIRE(why);
    CHECK((why->reason == RejectReason::LoadOrderMismatch));
    REQUIRE(heard);
    CHECK(guest.state() == ClientSession::State::Rejected);
    CHECK(guest.failure().empty());
}

TEST_CASE("collected: a magazine or bobblehead anyone finds reaches every player once, also who joins later") {
    std::vector<Collected> hostGot, aGot, bGot, cGot;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onCollected = [&](const Collected& g) { hostGot.push_back(g); };
    aCb.onCollected = [&](const Collected& g) { aGot.push_back(g); };
    bCb.onCollected = [&](const Collected& g) { bGot.push_back(g); };
    cCb.onCollected = [&](const Collected& g) { cGot.push_back(g); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    const std::uint32_t grognak = 0x001D2471u, strength = 0x00178B63u, luck = 0x00178B5Au;
    // The host's save had the Luck bobblehead before anyone joined.
    CHECK(host.sendCollected(luck, true));
    CHECK_FALSE(host.sendCollected(luck));   // once only
    CHECK_FALSE(host.sendCollected(0));
    a.join("host");
    b.join("host");
    pump();
    REQUIRE(aGot.size() == 1);
    CHECK((aGot[0] == Collected{kNoPlayer, luck}));
    REQUIRE(bGot.size() == 1);

    a.sendCollected(grognak);                // a guest reads a magazine
    pump();
    REQUIRE(hostGot.size() == 1);
    CHECK((hostGot[0] == Collected{a.playerId(), grognak}));
    CHECK(aGot.size() == 1);                 // not back to the one who found it
    REQUIRE(bGot.size() == 2);
    CHECK((bGot[1] == Collected{a.playerId(), grognak}));

    b.sendCollected(grognak);                // the other guest's own copy: the party has it
    pump();
    CHECK(hostGot.size() == 1);
    CHECK(aGot.size() == 1);

    host.sendCollected(strength);            // the host finds a bobblehead
    pump();
    REQUIRE(aGot.size() == 2);
    CHECK((aGot[1] == Collected{kHostPlayer, strength}));
    CHECK(hostGot.size() == 1);

    // Who joins later gets everything, in order.
    c.join("host");
    pump();
    REQUIRE(cGot.size() == 3);
    CHECK((cGot[0] == Collected{kNoPlayer, luck}));
    CHECK((cGot[1] == Collected{a.playerId(), grognak}));
    CHECK((cGot[2] == Collected{kHostPlayer, strength}));
    CHECK(host.collected().size() == 3);

    const auto back = decode(encode(Collected{3, strength}));
    REQUIRE(back.has_value());
    CHECK((std::get<Collected>(*back) == Collected{3, strength}));
    CHECK(isReliable(Collected{}));
}

TEST_CASE("collected: the world's copy someone picked up is named, so no one picks the same bobblehead up twice") {
    std::vector<Collected> hostGot, aGot, bGot, cGot;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onCollected = [&](const Collected& g) { hostGot.push_back(g); };
    aCb.onCollected = [&](const Collected& g) { aGot.push_back(g); };
    bCb.onCollected = [&](const Collected& g) { bGot.push_back(g); };
    cCb.onCollected = [&](const Collected& g) { cGot.push_back(g); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();
    const std::uint32_t perception = 0x00178B5Du, museumCopy = 0x00180A2Fu, otherCopy = 0x00012345u;
    // The host picks up the Perception bobblehead in the museum: the guests hear which copy.
    CHECK(host.sendCollected(perception, false, museumCopy));
    pump();
    REQUIRE(aGot.size() == 1);
    CHECK((aGot[0] == Collected{kHostPlayer, perception, museumCopy}));
    REQUIRE(bGot.size() == 1);
    // The same copy again is no news.
    CHECK_FALSE(host.sendCollected(perception, false, museumCopy));
    // A guest still got hold of another world copy of a record the party has: that copy is
    // still switched off for everyone else (the record itself is not given twice by the games).
    a.sendCollected(perception, otherCopy);
    pump();
    REQUIRE(hostGot.size() == 1);
    CHECK((hostGot[0] == Collected{a.playerId(), perception, otherCopy}));
    REQUIRE(bGot.size() == 2);
    CHECK((bGot[1] == Collected{a.playerId(), perception, otherCopy}));
    CHECK(aGot.size() == 1);
    // Without a world copy, a record the party has is not passed on.
    b.sendCollected(perception);
    pump();
    CHECK(hostGot.size() == 1);
    CHECK(aGot.size() == 1);
    // Who joins later hears both copies.
    c.join("host");
    pump();
    REQUIRE(cGot.size() == 2);
    CHECK(cGot[0].ref == museumCopy);
    CHECK(cGot[1].ref == otherCopy);

    const auto back = decode(encode(Collected{3, perception, museumCopy}));
    REQUIRE(back.has_value());
    CHECK((std::get<Collected>(*back) == Collected{3, perception, museumCopy}));
}

TEST_CASE("quests: a quest change in any player's game reaches every player once, also who joins later") {
    std::vector<QuestProgress> hostGot, aGot, bGot, cGot;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onQuest = [&](const QuestProgress& q) { hostGot.push_back(q); };
    aCb.onQuest = [&](const QuestProgress& q) { aGot.push_back(q); };
    bCb.onQuest = [&](const QuestProgress& q) { bGot.push_back(q); };
    cCb.onQuest = [&](const QuestProgress& q) { cGot.push_back(q); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    const std::uint32_t mq102 = 0x0001CC2Au, mq103 = 0x0001BC9Cu;
    a.join("host");
    b.join("host");
    pump();

    CHECK(host.sendQuest(mq102, QuestChange::Stage, 20));  // the host talks to Codsworth
    CHECK_FALSE(host.sendQuest(0, QuestChange::Stage, 20));
    pump();
    REQUIRE(aGot.size() == 1);
    CHECK((aGot[0] == QuestProgress{kHostPlayer, mq102, QuestChange::Stage, 20, false}));
    REQUIRE(bGot.size() == 1);
    CHECK(hostGot.empty());

    // Guest A finishes an objective; the host's game and B's do the same.
    a.sendQuest(mq102, QuestChange::ObjectiveDone, 2);
    pump();
    REQUIRE(hostGot.size() == 1);
    CHECK((hostGot[0] == QuestProgress{a.playerId(), mq102, QuestChange::ObjectiveDone, 2, false}));
    CHECK(aGot.size() == 1);                 // not back to the one who did it
    REQUIRE(bGot.size() == 2);
    CHECK((bGot[1] == QuestProgress{a.playerId(), mq102, QuestChange::ObjectiveDone, 2, false}));

    // The same change reported by B's and the host's own copies a moment later is an echo.
    b.sendQuest(mq102, QuestChange::ObjectiveDone, 2);
    pump();
    CHECK_FALSE(host.sendQuest(mq102, QuestChange::ObjectiveDone, 2));
    pump();
    CHECK(hostGot.size() == 1);
    CHECK(aGot.size() == 1);
    CHECK(bGot.size() == 2);

    // Much later the same stage again (a radiant quest that started over) is news.
    for (Tick i = 0; i < kQuestRepeatTicks; ++i) {
        ++now;
        host.update(now);
        a.update(now);
        b.update(now);
    }
    CHECK(host.sendQuest(mq102, QuestChange::ObjectiveDone, 2));
    CHECK(host.sendQuest(mq103, QuestChange::Completed, 0));
    pump();
    CHECK(aGot.size() == 3);

    // Who joins later catches up on everything, in order, marked late.
    c.join("host");
    pump();
    REQUIRE(cGot.size() == 4);
    CHECK((cGot[0] == QuestProgress{kHostPlayer, mq102, QuestChange::Stage, 20, true}));
    CHECK((cGot[1] == QuestProgress{a.playerId(), mq102, QuestChange::ObjectiveDone, 2, true}));
    CHECK((cGot[3] == QuestProgress{kHostPlayer, mq103, QuestChange::Completed, 0, true}));
    CHECK(host.quests().size() == 4);

    const QuestProgress sample{3, mq102, QuestChange::ObjectiveFailed, 7, true};
    const auto back = decode(encode(sample));
    REQUIRE(back.has_value());
    CHECK((std::get<QuestProgress>(*back) == sample));
    CHECK(isReliable(QuestProgress{}));
    auto bad = encode(sample);
    bad[1 + 1 + 4] = 0;  // type, player, quest: then the change, 0 is no change at all
    CHECK_FALSE(decode(bad).has_value());
}

TEST_CASE("containers: what one player takes or puts in reaches everyone else, also who joins later") {
    std::vector<ContainerChange> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onContainer = [&](const ContainerChange& c) { hostHeard.push_back(c); };
    aCb.onContainer = [&](const ContainerChange& c) { aHeard.push_back(c); };
    bCb.onContainer = [&](const ContainerChange& c) { bHeard.push_back(c); };
    cCb.onContainer = [&](const ContainerChange& c) { cHeard.push_back(c); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t box = 0x0001F2A3u, stimpak = 0x00023736u, water = 0x000366C0u;
    host.sendContainer(box, stimpak, -1);   // the host takes the stimpak
    pump();
    CHECK(hostHeard.empty());               // nobody hears their own
    REQUIRE(aHeard.size() == 1);
    CHECK((aHeard[0] == ContainerChange{kHostPlayer, box, stimpak, -1}));
    REQUIRE(bHeard.size() == 1);

    a.sendContainer(box, water, -1);        // a guest takes the water
    a.sendContainer(box, water, 0);         // nothing: not sent
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == ContainerChange{a.playerId(), box, water, -1}));
    CHECK(aHeard.size() == 1);              // not back to the one who did it
    REQUIRE(bHeard.size() == 2);
    CHECK((bHeard[1] == ContainerChange{a.playerId(), box, water, -1}));

    b.sendContainer(box, water, 1);         // another guest puts a water back: evens out
    pump();
    CHECK(hostHeard.size() == 2);
    CHECK(aHeard.size() == 2);

    // Who joins later hears what is still different from the start: the stimpak only.
    c.join("host");
    pump();
    REQUIRE(cHeard.size() == 1);
    CHECK((cHeard[0] == ContainerChange{kNoPlayer, box, stimpak, -1}));

    // Round trip through the wire format, negative counts included.
    const auto bytes = encode(ContainerChange{2, box, stimpak, -37});
    const auto back = decode(bytes);
    REQUIRE(back.has_value());
    CHECK((std::get<ContainerChange>(*back) == ContainerChange{2, box, stimpak, -37}));
    CHECK(isReliable(ContainerChange{}));

    // What the box holds in the host's game goes to every guest, whole.
    ContainerContents holds{box, {{water, 2}, {stimpak, 1}}};
    const auto wire = decode(encode(holds));
    REQUIRE(wire.has_value());
    CHECK((std::get<ContainerContents>(*wire) == holds));
    CHECK(isReliable(holds));
    // A weapon with its own parts goes with them; the same record without is another entry.
    ContainerContents built{box, {{0x00024F55u, 1, {0x0001A0Bu, 0x0002B1Cu}}, {0x00024F55u, 1}}};
    const auto builtWire = decode(encode(built));
    REQUIRE(builtWire.has_value());
    CHECK((std::get<ContainerContents>(*builtWire) == built));
    // What one of the host's actors wears and holds goes to the guests whole, parts too.
    const NpcGear gear{7, {{0x00024F55u, {0x0001A0Bu, 0x0002B1Cu}}, {0x0001EED7u, {}}}};
    const auto gearWire = decode(encode(gear));
    REQUIRE(gearWire.has_value());
    CHECK((std::get<NpcGear>(*gearWire) == gear));
    CHECK(isReliable(gear));
    // A random encounter of the host's and who fills its roles goes to the guests whole.
    const Encounter enc{0x001942D7u, 0x00118091u, true, {{3, 0, 0x00194335u}, {7, 2, 0xFF0017E6u}}};
    const auto encWire = decode(encode(enc));
    REQUIRE(encWire.has_value());
    CHECK((std::get<Encounter>(*encWire) == enc));
    CHECK(isReliable(enc));
    const auto over = decode(encode(Encounter{0x001942D7u, 0, false, {}}));
    REQUIRE(over.has_value());
    CHECK(!std::get<Encounter>(*over).running);
    ContainerContents big{box, {}};
    for (std::uint32_t i = 0; i < kMaxContainerItems + 50; ++i) big.items.push_back({0x1000u + i, static_cast<std::int32_t>(i)});
    const auto cut = decode(encode(big));
    REQUIRE(cut.has_value());
    CHECK(std::get<ContainerContents>(*cut).items.size() == kMaxContainerItems);
}

TEST_CASE("containers: the host's contents of a container reach every guest") {
    std::vector<ContainerContents> aHolds, bHolds;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb;
    aCb.onContents = [&](const ContainerContents& c) { aHolds.push_back(c); };
    bCb.onContents = [&](const ContainerContents& c) { bHolds.push_back(c); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();
    const ContainerContents holds{0x0001F2A3u, {{0x00023736u, 1}, {0x000366C0u, 2}}};
    host.sendContents(holds);
    host.sendContents(ContainerContents{0x0001F2A4u, {}});   // an empty one is news too
    host.sendContents(ContainerContents{});                  // no container: not sent
    pump();
    REQUIRE(aHolds.size() == 2);
    CHECK(aHolds[0].container == holds.container);
    CHECK((aHolds[0].items == holds.items));
    CHECK(aHolds[0].from == kHostPlayer);
    CHECK(aHolds[1].items.empty());
    CHECK(bHolds.size() == 2);

    // A guest far from the host says what a box holds in its game: the host hears it with
    // the guest's id on it, and so does the other guest, not the one who said it.
    a.sendContents(ContainerContents{0x0002AAAAu, {{0x0000000Fu, 12}}, 3 /* whatever A claims */});
    pump();
    CHECK(aHolds.size() == 2);
    REQUIRE(bHolds.size() == 3);
    CHECK(bHolds[2].container == 0x0002AAAAu);
    CHECK(bHolds[2].from == a.playerId());
    REQUIRE(bHolds[2].items.size() == 1);
    CHECK(bHolds[2].items[0].count == 12);
    // The host passing a guest's word on to someone keeps whose word it was.
    host.sendContents(bHolds[2]);
    pump();
    REQUIRE(aHolds.size() == 3);
    CHECK(aHolds[2].from == a.playerId());
}

TEST_CASE("doors and fridges: what one player opens or closes reaches everyone else, also who joins later") {
    std::vector<OpenState> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onOpenState = [&](const OpenState& o) { hostHeard.push_back(o); };
    aCb.onOpenState = [&](const OpenState& o) { aHeard.push_back(o); };
    bCb.onOpenState = [&](const OpenState& o) { bHeard.push_back(o); };
    cCb.onOpenState = [&](const OpenState& o) { cHeard.push_back(o); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t fridge = 0x0001F2A4u, door = 0x0002B0C1u;
    a.sendOpenState(fridge, true);           // a guest opens the fridge
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == OpenState{a.playerId(), fridge, true}));
    CHECK(aHeard.empty());                   // not back to the one who did it
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0] == OpenState{a.playerId(), fridge, true}));

    host.sendOpenState(door, true);          // the host opens a door
    a.sendOpenState(fridge, false);          // the guest closes the fridge again
    a.sendOpenState(0, true);                // nothing: not sent
    pump();
    CHECK(hostHeard.size() == 2);
    REQUIRE(aHeard.size() == 1);
    CHECK((aHeard[0] == OpenState{kHostPlayer, door, true}));
    CHECK(bHeard.size() == 3);

    // Who joins later hears how things stand now: the door open, the fridge closed.
    c.join("host");
    pump();
    REQUIRE(cHeard.size() == 2);
    const bool doorOpen = std::any_of(cHeard.begin(), cHeard.end(),
                                      [&](const OpenState& o) { return o == OpenState{kNoPlayer, door, true}; });
    const bool fridgeShut = std::any_of(cHeard.begin(), cHeard.end(),
                                        [&](const OpenState& o) { return o == OpenState{kNoPlayer, fridge, false}; });
    CHECK(doorOpen);
    CHECK(fridgeShut);

    const auto back = decode(encode(OpenState{3, door, true}));
    REQUIRE(back.has_value());
    CHECK((std::get<OpenState>(*back) == OpenState{3, door, true}));
    CHECK(isReliable(OpenState{}));
}

TEST_CASE("switches: a trap, a mine, a turret or a fixture switched in one game is told to the others; who joins later hears how things stand") {
    std::vector<WorldSwitch> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onWorldSwitch = [&](const WorldSwitch& s) { hostHeard.push_back(s); };
    aCb.onWorldSwitch = [&](const WorldSwitch& s) { aHeard.push_back(s); };
    bCb.onWorldSwitch = [&](const WorldSwitch& s) { bHeard.push_back(s); };
    cCb.onWorldSwitch = [&](const WorldSwitch& s) { cHeard.push_back(s); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t wire = 0x000A1B2C, wireBase = 0x0004D4F0, mine = 0x000B0001, mineBase = 0x000E56C2,
                        turret = 0x000C0002, grid = 0x000D0003;
    // A guest disarms a tripwire: an event for the host and the other guest, not back to it.
    a.sendWorldSwitch({kNoPlayer, wire, wireBase, SwitchKind::Used, 0});
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == WorldSwitch{a.playerId(), wire, wireBase, SwitchKind::Used, 0}));
    CHECK(aHeard.empty());
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0] == WorldSwitch{a.playerId(), wire, wireBase, SwitchKind::Used, 0}));

    // A guest switches a turret off and on its terminal turns it on everyone; the host
    // picks up a mine; a terminal switches a laser grid off, then on again.
    a.sendWorldSwitch({kNoPlayer, turret, 0, SwitchKind::ActorOff, 1});
    a.sendWorldSwitch({kNoPlayer, turret, 0, SwitchKind::ActorAggression, 3});
    host.sendWorldSwitch({kNoPlayer, mine, mineBase, SwitchKind::MineDisarmed, 0});
    host.sendWorldSwitch({kNoPlayer, grid, 0, SwitchKind::Enabled, 0});
    host.sendWorldSwitch({kNoPlayer, grid, 0, SwitchKind::Enabled, 1});
    a.sendWorldSwitch({kNoPlayer, 0, 0, SwitchKind::Enabled, 1});                     // nothing: not sent
    a.sendWorldSwitch({kNoPlayer, grid, 0, static_cast<SwitchKind>(0), 1});           // no such kind: not sent
    pump();
    CHECK(hostHeard.size() == 3);
    REQUIRE(aHeard.size() == 3);
    CHECK((aHeard[0] == WorldSwitch{kHostPlayer, mine, mineBase, SwitchKind::MineDisarmed, 0}));
    CHECK((aHeard[2] == WorldSwitch{kHostPlayer, grid, 0, SwitchKind::Enabled, 1}));
    CHECK(bHeard.size() == 6);

    // Who joins later hears how things stand now, and nothing of the tripwire being used.
    c.join("host");
    pump();
    CHECK(cHeard.size() == 4);
    const auto heard = [&](const WorldSwitch& s) { return std::find(cHeard.begin(), cHeard.end(), s) != cHeard.end(); };
    CHECK(heard({kNoPlayer, turret, 0, SwitchKind::ActorOff, 1}));
    CHECK(heard({kNoPlayer, turret, 0, SwitchKind::ActorAggression, 3}));
    CHECK(heard({kNoPlayer, mine, mineBase, SwitchKind::MineDisarmed, 0}));
    CHECK(heard({kNoPlayer, grid, 0, SwitchKind::Enabled, 1}));
    CHECK(std::none_of(cHeard.begin(), cHeard.end(), [](const WorldSwitch& s) { return s.kind == SwitchKind::Used; }));

    const auto back = decode(encode(WorldSwitch{3, mine, mineBase, SwitchKind::MineExploded, 0}));
    REQUIRE(back.has_value());
    CHECK((std::get<WorldSwitch>(*back) == WorldSwitch{3, mine, mineBase, SwitchKind::MineExploded, 0}));
    auto bad = encode(WorldSwitch{3, mine, mineBase, SwitchKind::MineExploded, 0});
    bad[10] = 99;  // the kind byte
    CHECK(!decode(bad).has_value());
    CHECK(isReliable(WorldSwitch{}));
    CHECK(switchSlot(SwitchKind::MineDisarmed) == switchSlot(SwitchKind::MineExploded));
}

TEST_CASE("story: talks, world values, scenes and crafting news reach every other game") {
    std::vector<StoryEvent> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onStory = [&](const StoryEvent& e) { hostHeard.push_back(e); };
    aCb.onStory = [&](const StoryEvent& e) { aHeard.push_back(e); };
    bCb.onStory = [&](const StoryEvent& e) { bHeard.push_back(e); };
    cCb.onStory = [&](const StoryEvent& e) { cHeard.push_back(e); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t preston = 0x0001A4D7, prestonBase = 0x00019FD9, global = 0x000E0C91, scene = 0x000A7D3C;
    a.sendStory(StoryKind::TalkBegan, preston, prestonBase, 0.f);   // a guest talks to Preston
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == StoryEvent{a.playerId(), StoryKind::TalkBegan, preston, prestonBase, 0.f}));
    CHECK(aHeard.empty());                   // not back to who did it
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0] == hostHeard[0]));

    a.sendStory(StoryKind::WorldValue, global, 0, 2.f);   // the talk set a global variable
    a.sendStory(StoryKind::Scene, scene, 1, 1.f);         // a guest has no say in which scenes play
    a.sendStory(StoryKind::Made, 0x00023736, 0, 0.f);     // nothing made: not sent
    pump();
    REQUIRE(hostHeard.size() == 2);
    CHECK((hostHeard[1] == StoryEvent{a.playerId(), StoryKind::WorldValue, global, 0, 2.f}));
    CHECK(bHeard.size() == 2);

    b.sendStory(StoryKind::WorldValue, global, 0, 2.f);   // another game saw the same: no news
    host.sendStory(StoryKind::Scene, scene, 3, 1.f);      // the host's scene
    host.sendStory(StoryKind::Made, 0x00023736, 2, 0.f);  // the host made two stimpaks
    pump();
    CHECK(hostHeard.size() == 2);
    REQUIRE(aHeard.size() == 2);
    CHECK((aHeard[0] == StoryEvent{kHostPlayer, StoryKind::Scene, scene, 3, 1.f}));
    CHECK((aHeard[1] == StoryEvent{kHostPlayer, StoryKind::Made, 0x00023736, 2, 0.f}));
    CHECK(bHeard.size() == 4);

    // Who joins later hears what talks changed in the world, nothing else.
    c.join("host");
    pump();
    REQUIRE(cHeard.size() == 1);
    CHECK((cHeard[0] == StoryEvent{kNoPlayer, StoryKind::WorldValue, global, 0, 2.f}));

    const auto back = decode(encode(StoryEvent{3, StoryKind::Made, 0x00023736, 4, 1.f}));
    REQUIRE(back.has_value());
    CHECK((std::get<StoryEvent>(*back) == StoryEvent{3, StoryKind::Made, 0x00023736, 4, 1.f}));
    CHECK(isReliable(StoryEvent{}));
}

TEST_CASE("locks: a lock one player's game opens is open for everyone else, also for who joins later") {
    std::vector<LockState> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onLockState = [&](const LockState& l) { hostHeard.push_back(l); };
    aCb.onLockState = [&](const LockState& l) { aHeard.push_back(l); };
    bCb.onLockState = [&](const LockState& l) { bHeard.push_back(l); };
    cCb.onLockState = [&](const LockState& l) { cHeard.push_back(l); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t gate = 0x0005C66C, safe = 0x00077A90;
    a.sendLockState(gate, false);            // a guest opens the gate at its terminal
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == LockState{a.playerId(), gate, false}));
    CHECK(aHeard.empty());                   // not back to who did it
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0] == LockState{a.playerId(), gate, false}));

    host.sendLockState(safe, false);         // the host picks a safe
    host.sendLockState(safe, true);          // ... and a script locks it again
    a.sendLockState(0, false);               // nothing: not sent
    pump();
    CHECK(hostHeard.size() == 1);
    REQUIRE(aHeard.size() == 2);
    CHECK((aHeard[1] == LockState{kHostPlayer, safe, true}));
    CHECK(bHeard.size() == 3);

    // Who joins later hears how things stand now: the gate unlocked, the safe locked.
    c.join("host");
    pump();
    REQUIRE(cHeard.size() == 2);
    CHECK(std::any_of(cHeard.begin(), cHeard.end(), [&](const LockState& l) { return l == LockState{kNoPlayer, gate, false}; }));
    CHECK(std::any_of(cHeard.begin(), cHeard.end(), [&](const LockState& l) { return l == LockState{kNoPlayer, safe, true}; }));

    const auto back = decode(encode(LockState{3, gate, true}));
    REQUIRE(back.has_value());
    CHECK((std::get<LockState>(*back) == LockState{3, gate, true}));
    CHECK(isReliable(LockState{}));
}

TEST_CASE("settlements: the host's facts reach everyone and who joins later; a guest's job wish reaches the host only") {
    std::vector<SettlementFact> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onFact = [&](const SettlementFact& f) { hostHeard.push_back(f); };
    aCb.onFact = [&](const SettlementFact& f) { aHeard.push_back(f); };
    bCb.onFact = [&](const SettlementFact& f) { bHeard.push_back(f); };
    cCb.onFact = [&](const SettlementFact& f) { cHeard.push_back(f); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t bench = 0x000250FE, food = 0x00000331, settler = 0xFF001234;
    SettlementFact rating;
    rating.kind = FactKind::Value;
    rating.subject = {kNoPlayer, bench};
    rating.a = food;
    rating.value = 6.f;
    host.sendFact(rating);
    rating.value = 8.f;
    host.sendFact(rating);           // the newer value replaces the older one
    pump();
    REQUIRE(aHeard.size() == 2);
    CHECK(aHeard[1].player == kHostPlayer);
    CHECK(aHeard[1].value == 8.f);
    CHECK(bHeard.size() == 2);
    CHECK(host.factsKept() == 1);

    // A guest builds a generator and a lamp and strings a wire between them.
    WorkshopChange built;
    built.what = BuildChange::Placed;
    built.base = 0x0001F8B2;
    built.ref = 0xFF000A01;
    a.sendWorkshop(built);
    built.ref = 0xFF000A02;
    a.sendWorkshop(built);
    built.ref = 0xFF000A03;
    a.sendWorkshop(built);
    SettlementFact wire;
    wire.kind = FactKind::Wire;
    wire.subject = {a.playerId(), 0xFF000A03};
    wire.x = {a.playerId(), 0xFF000A01};
    wire.y = {a.playerId(), 0xFF000A02};
    wire.a = 0x0001D971;
    a.sendFact(wire);
    // ... flips a switch the host built, and wants a settler in a bed.
    SettlementFact flip;
    flip.kind = FactKind::Open;
    flip.subject = {kHostPlayer, 0xFF000B01};
    flip.value = 1.f;
    a.sendFact(flip);
    SettlementFact job;
    job.kind = FactKind::Assign;
    job.subject = {a.playerId(), 0xFF000A02};
    job.x = {kNoPlayer, settler};
    a.sendFact(job);
    // What only the host may say is dropped; so is a wire named as another player's.
    rating.value = 99.f;
    a.sendFact(rating);
    wire.subject.maker = kHostPlayer;
    a.sendFact(wire);
    pump();
    REQUIRE(hostHeard.size() == 3);
    CHECK(hostHeard[0].kind == FactKind::Wire);
    CHECK(hostHeard[0].player == a.playerId());
    CHECK(hostHeard[1].kind == FactKind::Open);
    CHECK(hostHeard[2].kind == FactKind::Assign);
    CHECK(hostHeard[2].x.ref == settler);
    REQUIRE(bHeard.size() == 4);     // the wire and the switch, not the wish
    CHECK(bHeard[2].kind == FactKind::Wire);
    CHECK(bHeard[3].kind == FactKind::Open);
    CHECK(aHeard.size() == 2);       // nothing of its own comes back
    CHECK(host.factsKept() == 3);

    // The host's game gave the settler the bed: everyone hears how it stands.
    job.x = {kNoPlayer, settler};
    host.sendFact(job);
    pump();
    CHECK(aHeard.size() == 3);
    CHECK(host.factsKept() == 4);

    // The lamp is scrapped: its wire and its owner go with it.
    built.what = BuildChange::Removed;
    built.maker = a.playerId();
    built.ref = 0xFF000A02;
    a.sendWorkshop(built);
    pump();
    CHECK(host.factsKept() == 2);

    // Who joins later hears how things stand now.
    c.join("host");
    pump();
    REQUIRE(cHeard.size() == 2);
    CHECK(std::all_of(cHeard.begin(), cHeard.end(), [](const SettlementFact& f) { return f.player == kNoPlayer; }));
    CHECK(std::any_of(cHeard.begin(), cHeard.end(),
                      [&](const SettlementFact& f) { return f.kind == FactKind::Value && f.a == food && f.value == 8.f; }));
    CHECK(std::any_of(cHeard.begin(), cHeard.end(), [&](const SettlementFact& f) { return f.kind == FactKind::Open; }));

    const auto back = decode(encode(wire));
    REQUIRE(back.has_value());
    CHECK((std::get<SettlementFact>(*back) == wire));
    CHECK(isReliable(SettlementFact{}));
}

TEST_CASE("triggers: a guest walking into a trigger box is told to the host only, as that guest") {
    std::vector<TriggerEnter> hostHeard, aHeard, bHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb;
    hostCb.onTrigger = [&](const TriggerEnter& t) { hostHeard.push_back(t); };
    aCb.onTrigger = [&](const TriggerEnter& t) { aHeard.push_back(t); };
    bCb.onTrigger = [&](const TriggerEnter& t) { bHeard.push_back(t); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t roachTrigger = 0x0001D4F2u;
    a.sendTrigger(roachTrigger, 1);
    a.sendTrigger(0, 1);              // no trigger: not sent
    a.sendTrigger(roachTrigger, 2);   // no such slot: not sent
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == TriggerEnter{a.playerId(), roachTrigger, 1}));
    CHECK(bHeard.empty());            // a guest's walk-in goes to the host only

    // What the host's game ran goes to every guest, the one who walked in included.
    host.sendTriggerRan(roachTrigger, 1, a.playerId());
    host.sendTriggerRan(0, 1, kHostPlayer);   // no trigger: not sent
    pump();
    REQUIRE(aHeard.size() == 1);
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0] == TriggerEnter{a.playerId(), roachTrigger, 1}));
    CHECK(hostHeard.size() == 1);     // not back to the host

    const auto back = decode(encode(TriggerEnter{3, roachTrigger, 0}));
    REQUIRE(back.has_value());
    CHECK((std::get<TriggerEnter>(*back) == TriggerEnter{3, roachTrigger, 0}));
    CHECK(isReliable(TriggerEnter{}));
}

TEST_CASE("destruction: a barrel one player sees burn or blow up does so for everyone, also who joins later") {
    std::vector<Destruction> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onDestruction = [&](const Destruction& d) { hostHeard.push_back(d); };
    aCb.onDestruction = [&](const Destruction& d) { aHeard.push_back(d); };
    bCb.onDestruction = [&](const Destruction& d) { bHeard.push_back(d); };
    cCb.onDestruction = [&](const Destruction& d) { cHeard.push_back(d); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t barrel = 0x0001A2B3u, car = 0x0003C4D5u;
    a.sendDestruction(barrel, 1);            // a guest shot the barrel: it burns
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == Destruction{a.playerId(), barrel, 1}));
    CHECK(aHeard.empty());                   // not back to the one who saw it
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0] == Destruction{a.playerId(), barrel, 1}));

    // Both games burn it down; the guest that already heard stage 1 from A says it too: no news.
    b.sendDestruction(barrel, 1);
    host.sendDestruction(barrel, 1);
    a.sendDestruction(0, 2);                 // nothing: not sent
    a.sendDestruction(car, 0);               // nothing: whole is not news
    pump();
    CHECK(hostHeard.size() == 1);
    CHECK(aHeard.empty());
    CHECK(bHeard.size() == 1);

    host.sendDestruction(barrel, 2);         // it blows up in the host's game first
    host.sendDestruction(car, 1);
    pump();
    REQUIRE(aHeard.size() == 2);
    CHECK((aHeard[0] == Destruction{kHostPlayer, barrel, 2}));
    CHECK(bHeard.size() == 3);

    // Who joins later hears how far each is broken now.
    c.join("host");
    pump();
    REQUIRE(cHeard.size() == 2);
    CHECK(std::any_of(cHeard.begin(), cHeard.end(), [&](const Destruction& d) { return d == Destruction{kNoPlayer, barrel, 2}; }));
    CHECK(std::any_of(cHeard.begin(), cHeard.end(), [&](const Destruction& d) { return d == Destruction{kNoPlayer, car, 1}; }));

    const auto back = decode(encode(Destruction{3, car, 4}));
    REQUIRE(back.has_value());
    CHECK((std::get<Destruction>(*back) == Destruction{3, car, 4}));
    CHECK(isReliable(Destruction{}));
}

TEST_CASE("radio: a line the host's radio starts reaches every guest, not later joiners") {
    std::vector<RadioLine> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onRadio = [&](const RadioLine& r) { hostHeard.push_back(r); };
    aCb.onRadio = [&](const RadioLine& r) { aHeard.push_back(r); };
    bCb.onRadio = [&](const RadioLine& r) { bHeard.push_back(r); };
    cCb.onRadio = [&](const RadioLine& r) { cHeard.push_back(r); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    // Diamond City Radio's song loop (scene DiamondCityRadioMusicScene2, songs topic).
    const RadioLine song{0x00087768u, 0x00087749u, 0x00019331u, 0};
    host.sendRadio(song);
    host.sendRadio(RadioLine{0, 0x00087749u, 0x00019331u, 0});  // nothing: no scene
    host.sendRadio(RadioLine{0x00087768u, 0, 0, 0});            // nothing: no topic
    pump();
    REQUIRE(aHeard.size() == 1);
    CHECK(aHeard[0] == song);
    REQUIRE(bHeard.size() == 1);
    CHECK(bHeard[0] == song);
    CHECK(hostHeard.empty());

    // A song cannot be joined half way: who joins later waits for the next line.
    c.join("host");
    pump();
    CHECK(cHeard.empty());
    const RadioLine outro{0x00087768u, 0x00087748u, 0, 48};
    host.sendRadio(outro);
    pump();
    REQUIRE(cHeard.size() == 1);
    CHECK(cHeard[0] == outro);

    const auto back = decode(encode(RadioLine{0x0001FA59u, 0x0001FA4Fu, 0x00123456u, 7}));
    REQUIRE(back.has_value());
    CHECK((std::get<RadioLine>(*back) == RadioLine{0x0001FA59u, 0x0001FA4Fu, 0x00123456u, 7}));
    // A line the host hears, 312 ms after it started.
    const RadioLine heard{0x00087768u, 0x00087749u, 0x00144A5Fu, 0, 312};
    const auto back2 = decode(encode(heard));
    REQUIRE(back2.has_value());
    CHECK(std::get<RadioLine>(*back2) == heard);
    CHECK(std::get<RadioLine>(*back2).liveMs == 312);
    CHECK(isReliable(RadioLine{}));
}

TEST_CASE("quest rewards: what one player was handed reaches every other player") {
    std::vector<QuestReward> hostHeard, aHeard, bHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb;
    hostCb.onQuestReward = [&](const QuestReward& r) { hostHeard.push_back(r); };
    aCb.onQuestReward = [&](const QuestReward& r) { aHeard.push_back(r); };
    bCb.onQuestReward = [&](const QuestReward& r) { bHeard.push_back(r); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t caps = 0x0000000Fu, cells = 0x000C1897u, min00 = 0x001A001Cu;
    // Preston paid the host: both guests hear it, the host doesn't hear itself.
    host.sendQuestReward(caps, 100, min00);
    host.sendQuestReward(cells, 50, min00);
    host.sendQuestReward(0, 5, min00);              // nothing: no item
    host.sendQuestReward(caps, 0, min00);           // nothing: none of it
    host.sendQuestReward(0xFF001234u, 1, min00);    // nothing: made while playing, unknown elsewhere
    host.sendQuestReward(caps, kMaxRewardCount + 1, min00);  // nothing: no reward is that big
    pump();
    REQUIRE(aHeard.size() == 2);
    CHECK((aHeard[0] == QuestReward{kHostPlayer, caps, 100, min00}));
    CHECK((aHeard[1] == QuestReward{kHostPlayer, cells, 50, min00}));
    REQUIRE(bHeard.size() == 2);
    CHECK(hostHeard.empty());

    // Guest A was paid in a talk of its own (no quest moved on): the host and guest B hear
    // it, named as A's; A doesn't.
    a.sendQuestReward(caps, 25, 0);
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK(hostHeard[0].item == caps);
    CHECK(hostHeard[0].count == 25);
    CHECK(hostHeard[0].quest == 0);
    CHECK(hostHeard[0].player != kHostPlayer);
    REQUIRE(bHeard.size() == 3);
    CHECK(bHeard[2] == hostHeard[0]);
    CHECK(aHeard.size() == 2);

    const QuestReward sample{2, cells, 50, min00};
    const auto back = decode(encode(sample));
    REQUIRE(back.has_value());
    CHECK((std::get<QuestReward>(*back) == sample));
    CHECK_FALSE(decode(encode(QuestReward{2, 0xFF000001u, 1, 0})).has_value());
    CHECK(isReliable(QuestReward{}));
}

TEST_CASE("kill XP: what one player's game paid for a kill reaches every other player") {
    std::vector<KillXp> hostHeard, aHeard, bHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb;
    hostCb.onKillXp = [&](const KillXp& k) { hostHeard.push_back(k); };
    aCb.onKillXp = [&](const KillXp& k) { aHeard.push_back(k); };
    bCb.onKillXp = [&](const KillXp& k) { bHeard.push_back(k); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    // The host killed a raider: both guests hear it, the host doesn't hear itself.
    host.sendKillXp(0x0001FA04u, 10);
    host.sendKillXp(0, 10);           // nothing: no actor
    host.sendKillXp(0x0001FA04u, 0);  // nothing: no XP
    pump();
    REQUIRE(aHeard.size() == 1);
    CHECK(aHeard[0] == KillXp{kHostPlayer, 0x0001FA04u, 10});
    REQUIRE(bHeard.size() == 1);
    CHECK(hostHeard.empty());

    // Guest A killed a deathclaw: the host and guest B hear it, named as A's; A doesn't.
    a.sendKillXp(0x0001F15Bu, 72);
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK(hostHeard[0].actor == 0x0001F15Bu);
    CHECK(hostHeard[0].xp == 72);
    CHECK(hostHeard[0].player != kHostPlayer);
    REQUIRE(bHeard.size() == 2);
    CHECK(bHeard[1] == hostHeard[0]);
    CHECK(aHeard.size() == 1);

    const auto back = decode(encode(KillXp{2, 0xFF001370u, 33}));
    REQUIRE(back.has_value());
    CHECK((std::get<KillXp>(*back) == KillXp{2, 0xFF001370u, 33}));
    CHECK(isReliable(KillXp{}));
}


TEST_CASE("catch up: a guest past a loading screen hears again how the world stands") {
    struct Got {
        std::vector<OpenState>   doors;
        std::vector<Destruction> broken;
        std::vector<ObjectGone>  gone;
        std::vector<PlayerArea>  areas;
    };
    Got aGot, bGot, cGot;
    std::vector<PlayerId> hostCatchUps;
    const auto wire = [](Got& g) {
        SessionCallbacks cb;
        cb.onOpenState = [&g](const OpenState& o) { g.doors.push_back(o); };
        cb.onDestruction = [&g](const Destruction& d) { g.broken.push_back(d); };
        cb.onObjectGone = [&g](const ObjectGone& o) { g.gone.push_back(o); };
        cb.onArea = [&g](const PlayerArea& p) { g.areas.push_back(p); };
        return cb;
    };
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb;
    hostCb.onCatchUp = [&](PlayerId p) { hostCatchUps.push_back(p); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), wire(aGot)), b(*bNet, cfg("B", 7), wire(bGot)), c(*cNet, cfg("C", 7), wire(cGot));
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    CHECK_FALSE(a.catchUp());  // not in a session yet
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t door = 0x0001D00Du, car = 0x0003C4D5u, caps = 0x000A1234u, junk = 0x000B5678u, mine = 0x000C0001u;
    host.sendOpenState(door, true);
    host.sendDestruction(car, 4);
    host.sendObjectGone(caps);            // the host took a pile of caps from the world
    b.sendObjectGone(junk);               // guest B took something of the world
    a.sendObjectGone(mine);               // guest A took something itself
    host.sendObjectGone(0xFF001234u);     // an item made while playing: not kept
    host.setArea(0x00017DF7u);
    pump();
    // B then drops the junk again: it lies in the world, no longer gone.
    ObjectState dropped;
    dropped.ref = junk;
    dropped.base = 0x00059B02u;
    b.sendObjects({dropped}, true);
    pump();

    aGot = {};
    a.catchUp();
    pump();
    REQUIRE(hostCatchUps.size() == 1);
    CHECK(hostCatchUps[0] == a.playerId());
    REQUIRE(aGot.doors.size() == 1);
    CHECK((aGot.doors[0] == OpenState{kNoPlayer, door, true}));
    REQUIRE(aGot.broken.size() == 1);
    CHECK((aGot.broken[0] == Destruction{kNoPlayer, car, 4}));
    // Only the caps: the junk lies in the world again, A's own take its own game knows.
    REQUIRE(aGot.gone.size() == 1);
    CHECK(aGot.gone[0].ref == caps);
    CHECK(aGot.gone[0].owner == kHostPlayer);
    CHECK(std::any_of(aGot.areas.begin(), aGot.areas.end(), [](const PlayerArea& p) { return p == PlayerArea{kHostPlayer, 0x00017DF7u}; }));

    // Who joins later hears of the items taken from the world too (A's included).
    c.join("host");
    pump();
    CHECK(std::any_of(cGot.gone.begin(), cGot.gone.end(), [&](const ObjectGone& g) { return g.ref == caps; }));
    CHECK(std::any_of(cGot.gone.begin(), cGot.gone.end(), [&](const ObjectGone& g) { return g.ref == mine && g.owner == a.playerId(); }));
    CHECK_FALSE(std::any_of(cGot.gone.begin(), cGot.gone.end(), [&](const ObjectGone& g) { return g.ref == junk; }));

    const auto back = decode(encode(CatchUp{}));
    REQUIRE(back.has_value());
    CHECK(std::holds_alternative<CatchUp>(*back));
    CHECK(isReliable(CatchUp{}));
}

TEST_CASE("workshop: what one player builds, moves or scraps in a settlement is so for everyone, also who joins later") {
    std::vector<WorkshopChange> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onWorkshop = [&](const WorkshopChange& w) { hostHeard.push_back(w); };
    aCb.onWorkshop = [&](const WorkshopChange& w) { aHeard.push_back(w); };
    bCb.onWorkshop = [&](const WorkshopChange& w) { bHeard.push_back(w); };
    cCb.onWorkshop = [&](const WorkshopChange& w) { cHeard.push_back(w); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t bench = 0x000250FEu, house = 0x0001F2A0u, tree = 0x0001F2A1u, chair = 0x000A1B2Cu;
    const std::uint32_t aChair = 0xFF001234u, hostBed = 0xFF000777u;
    const auto change = [&](BuildChange what, PlayerId maker, std::uint32_t ref, float x = 0) {
        WorkshopChange w;
        w.what = what;
        w.maker = maker;
        w.ref = ref;
        w.base = what == BuildChange::Removed ? 0 : chair;
        w.pos = {x, 2, 3};
        w.workshop = bench;
        return w;
    };

    // A guest scraps a wrecked house of the world: gone for everyone.
    a.sendWorkshop(change(BuildChange::Removed, kNoPlayer, house));
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK(hostHeard[0].player == a.playerId());
    CHECK(hostHeard[0].ref == house);
    CHECK(aHeard.empty());                   // not back to the one who did it
    REQUIRE(bHeard.size() == 1);
    CHECK(bHeard[0].what == BuildChange::Removed);

    // The other guest and the host scrap the same house a moment later: no news.
    b.sendWorkshop(change(BuildChange::Removed, kNoPlayer, house));
    CHECK_FALSE(host.sendWorkshop(change(BuildChange::Removed, kNoPlayer, house)));
    // Moving what is gone, or something nobody ever built: dropped.
    b.sendWorkshop(change(BuildChange::Moved, kNoPlayer, house, 50));
    b.sendWorkshop(change(BuildChange::Moved, a.playerId(), 0xFF00AAAAu, 50));
    b.sendWorkshop(change(BuildChange::Removed, kHostPlayer, 0xFF00BBBBu));
    // Only the host's game says a settlement has been told in full.
    b.sendWorkshop(change(BuildChange::AllTold, kNoPlayer, 0));
    pump();
    CHECK(hostHeard.size() == 1);
    CHECK(aHeard.empty());
    CHECK(bHeard.size() == 1);

    // A guest builds a chair: it is that guest's, whatever maker it names.
    a.sendWorkshop(change(BuildChange::Placed, kNoPlayer, aChair, 10));
    pump();
    REQUIRE(hostHeard.size() == 2);
    CHECK(hostHeard[1].maker == a.playerId());
    REQUIRE(bHeard.size() == 2);
    CHECK(bHeard[1].maker == a.playerId());
    CHECK(bHeard[1].ref == aChair);

    // The other guest moves its copy of that chair, naming the builder's id; the host builds a bed.
    b.sendWorkshop(change(BuildChange::Moved, a.playerId(), aChair, 20));
    pump();
    CHECK(host.sendWorkshop(change(BuildChange::Placed, kHostPlayer, hostBed, 30)));
    pump();
    REQUIRE(aHeard.size() == 2);
    CHECK(aHeard[0].what == BuildChange::Moved);
    CHECK(aHeard[0].player == b.playerId());
    CHECK(aHeard[0].pos.x == 20);
    CHECK(aHeard[1].ref == hostBed);
    CHECK(bHeard.size() == 3);

    // The host scraps a tree and the guest's chair, and has told all of that settlement.
    CHECK(host.sendWorkshop(change(BuildChange::Removed, kNoPlayer, tree)));
    CHECK(host.sendWorkshop(change(BuildChange::Removed, a.playerId(), aChair)));
    WorkshopChange all;
    all.what = BuildChange::AllTold;
    all.workshop = bench;
    CHECK(host.sendWorkshop(all));
    CHECK_FALSE(host.sendWorkshop(all));
    pump();
    CHECK(aHeard.size() == 5);
    // The chair is gone: moving it now is dropped.
    b.sendWorkshop(change(BuildChange::Moved, a.playerId(), aChair, 99));
    pump();
    CHECK(aHeard.size() == 5);

    // Who joins later hears how the settlement stands: the bed, both scrapped things, all told.
    c.join("host");
    pump();
    REQUIRE(cHeard.size() == 4);
    const auto has = [&](BuildChange what, std::uint32_t ref) {
        return std::any_of(cHeard.begin(), cHeard.end(), [&](const WorkshopChange& w) {
            return w.what == what && w.ref == ref && w.player == kNoPlayer;
        });
    };
    CHECK(has(BuildChange::Placed, hostBed));
    CHECK(has(BuildChange::Removed, house));
    CHECK(has(BuildChange::Removed, tree));
    CHECK(std::any_of(cHeard.begin(), cHeard.end(),
                      [&](const WorkshopChange& w) { return w.what == BuildChange::AllTold && w.workshop == bench; }));

    // A guest past a loading screen hears it again.
    const auto before = aHeard.size();
    REQUIRE(a.catchUp());
    pump();
    CHECK(aHeard.size() == before + 4);

    auto sample = change(BuildChange::Moved, 2, aChair, 12.5f);
    sample.player = 3;
    sample.angle = {0.1f, 0.2f, 3.0f};
    sample.scale = 150;
    const auto back = decode(encode(sample));
    REQUIRE(back.has_value());
    CHECK((std::get<WorkshopChange>(*back) == sample));
    CHECK(isReliable(WorkshopChange{}));
}

TEST_CASE("thrown: a grenade one player throws flies, lies and blows up for everyone else") {
    std::vector<Thrown> hostHeard, aHeard, bHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb;
    hostCb.onThrown = [&](const Thrown& t) { hostHeard.push_back(t); };
    aCb.onThrown = [&](const Thrown& t) { aHeard.push_back(t); };
    bCb.onThrown = [&](const Thrown& t) { bHeard.push_back(t); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    Thrown t;
    t.player = 9;                            // a guest can't speak for someone else
    t.number = 1;
    t.phase = ThrowPhase::Flying;
    t.weapon = 0x000EEBEDu;
    t.projectile = 0x000E574Eu;
    t.explosion = 0x000E5750u;
    t.pos = {-70326.f, 80354.f, 7484.f};
    t.angle = {-0.434f, 0.f, 0.889f};
    t.vel = {900.f, 700.f, 150.f};
    a.sendThrown(t);
    pump();
    Thrown want = t;
    want.player = a.playerId();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == want));
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0] == want));
    CHECK(aHeard.empty());                   // not back to the thrower

    t.phase = ThrowPhase::Exploded;
    t.pos = {-68495.f, 81840.f, 7391.f};
    a.sendThrown(t);
    t.number = 0;                            // no number: not sent
    a.sendThrown(t);
    pump();
    REQUIRE(hostHeard.size() == 2);
    CHECK(hostHeard[1].phase == ThrowPhase::Exploded);
    CHECK(bHeard.size() == 2);

    Thrown mine;
    mine.number = 4;
    mine.phase = ThrowPhase::Resting;
    mine.weapon = 0x000E56C2u;
    host.sendThrown(mine);                   // the host lays a mine
    pump();
    REQUIRE(aHeard.size() == 1);
    CHECK(aHeard[0].player == kHostPlayer);
    CHECK(aHeard[0].phase == ThrowPhase::Resting);
    CHECK(bHeard.size() == 3);
    CHECK(hostHeard.size() == 2);

    const auto back = decode(encode(want));
    REQUIRE(back.has_value());
    CHECK((std::get<Thrown>(*back) == want));
    // Where it is in flight may be lost (the next one comes at once); the rest must arrive.
    CHECK(!isReliable(want));
    for (const auto phase : {ThrowPhase::Resting, ThrowPhase::Exploded, ThrowPhase::Gone}) {
        Thrown end = want;
        end.phase = phase;
        CHECK(isReliable(end));
    }
    auto bytes = encode(want);
    bytes[4] = 9;                            // no such phase
    CHECK(!decode(bytes).has_value());
}

TEST_CASE("the host's date, weather region and sky age travel with its clock") {
    WorldState s{0x001C3D5Eu, 23.9f, 20.f};
    s.daysPassed = 41.996f;
    s.year = 2287;
    s.month = 12;
    s.day = 3;
    s.region = 0x000E2C6D;
    s.skyAgeSec = 700;
    const auto back = decode(encode(s));
    REQUIRE(back.has_value());
    CHECK(std::get<WorldState>(*back) == s);
}

TEST_CASE("sleeping: the time passes once every player has slept or waited, for the first asker's hours") {
    std::vector<TimeSkip> hostHeard, aHeard, bHeard;
    std::uint32_t ms = 1000;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb;
    hostCb.onTimeSkip = [&](const TimeSkip& t) { hostHeard.push_back(t); };
    aCb.onTimeSkip = [&](const TimeSkip& t) { aHeard.push_back(t); };
    bCb.onTimeSkip = [&](const TimeSkip& t) { bHeard.push_back(t); };
    auto hostCfg = cfg("Host");
    hostCfg.clockMs = [&ms] { return ms; };
    HostSession host(*hostNet, hostCfg, hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    a.sendTimeSkip(8.f);                     // a guest sleeps eight hours: an ask, no time passes yet
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == TimeSkip{a.playerId(), TimeSkipPhase::Asked, 8.f, 1, 3}));
    REQUIRE(bHeard.size() == 1);
    CHECK(bHeard[0] == hostHeard[0]);
    REQUIRE(aHeard.size() == 1);

    a.sendTimeSkip(2.f);                     // the same player again: nothing new
    host.askTimeSkip(3.f);                   // the host lies down: two of three
    pump();
    REQUIRE(hostHeard.size() == 2);
    CHECK((hostHeard[1] == TimeSkip{a.playerId(), TimeSkipPhase::Asked, 8.f, 2, 3}));

    b.sendTimeSkip(1.f);                     // the last one: the first asker's eight hours pass
    pump();
    REQUIRE(hostHeard.size() == 3);
    CHECK((hostHeard[2] == TimeSkip{a.playerId(), TimeSkipPhase::Passed, 8.f, 0, 0}));
    REQUIRE(aHeard.size() == 3);
    CHECK(aHeard[2] == hostHeard[2]);
    CHECK(bHeard.back() == hostHeard[2]);

    host.askTimeSkip(6.f);                   // a new ask that nobody answers runs out
    pump();
    REQUIRE(hostHeard.size() == 4);
    CHECK((hostHeard[3] == TimeSkip{kHostPlayer, TimeSkipPhase::Asked, 6.f, 1, 3}));
    ms += 119000;
    pump();
    CHECK(hostHeard.size() == 4);
    ms += 2000;
    pump();
    REQUIRE(hostHeard.size() == 5);
    CHECK((hostHeard[4] == TimeSkip{kHostPlayer, TimeSkipPhase::Lapsed, 6.f, 0, 0}));
    CHECK(aHeard.back() == hostHeard[4]);

    // A guest cannot make the time pass by itself, and nonsense is not sent or not read.
    a.sendTimeSkip(0.f);
    a.sendTimeSkip(500.f);
    pump();
    CHECK(hostHeard.size() == 5);
    CHECK_FALSE(decode(encode(TimeSkip{1, TimeSkipPhase::Passed, 99.f, 0, 0})).has_value());
    const auto back = decode(encode(TimeSkip{2, TimeSkipPhase::Asked, 7.5f, 1, 2}));
    REQUIRE(back.has_value());
    CHECK((std::get<TimeSkip>(*back) == TimeSkip{2, TimeSkipPhase::Asked, 7.5f, 1, 2}));
    CHECK(isReliable(TimeSkip{}));
}

TEST_CASE("sleeping: the player who had not slept leaves, or one sleeper is enough by setting") {
    std::vector<TimeSkip> hostHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb;
    hostCb.onTimeSkip = [&](const TimeSkip& t) { hostHeard.push_back(t); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub);
    auto a = std::make_unique<ClientSession>(*aNet, cfg("A", 7));
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            if (a) a->update(now);
        }
    };
    a->join("host");
    pump();
    host.askTimeSkip(5.f);
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK(hostHeard[0].phase == TimeSkipPhase::Asked);
    a->leave();
    pump();
    pump();
    REQUIRE(hostHeard.size() == 2);
    CHECK((hostHeard[1] == TimeSkip{kHostPlayer, TimeSkipPhase::Passed, 5.f, 0, 0}));

    // timeSkipNeedsAll off: any player's sleep passes the time at once.
    std::vector<TimeSkip> heard2;
    auto hub2 = makeLoopbackHub();
    auto net2 = makeLoopbackTransport(hub2);
    auto c2 = cfg("Host");
    c2.timeSkipNeedsAll = false;
    SessionCallbacks cb2;
    cb2.onTimeSkip = [&](const TimeSkip& t) { heard2.push_back(t); };
    HostSession host2(*net2, c2, cb2);
    REQUIRE(host2.start(27015));
    auto gNet = makeLoopbackTransport(hub2);
    ClientSession g(*gNet, cfg("G", 7));
    g.join("host");
    for (Tick t = 1; t <= 3; ++t) { host2.update(t); g.update(t); }
    g.sendTimeSkip(4.f);
    for (Tick t = 4; t <= 6; ++t) { host2.update(t); g.update(t); }
    REQUIRE(heard2.size() == 1);
    CHECK((heard2[0] == TimeSkip{g.playerId(), TimeSkipPhase::Passed, 4.f, 0, 0}));
}

TEST_CASE("map markers: a place one player finds is on everyone's map, also for who joins later") {
    std::vector<MapMarkers> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onMapMarkers = [&](const MapMarkers& m) { hostHeard.push_back(m); };
    aCb.onMapMarkers = [&](const MapMarkers& m) { aHeard.push_back(m); };
    bCb.onMapMarkers = [&](const MapMarkers& m) { bHeard.push_back(m); };
    cCb.onMapMarkers = [&](const MapMarkers& m) { cHeard.push_back(m); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t sanctuary = 0x0002BE7F, concord = 0x0002BE80, lexington = 0x0002BE81;
    const std::uint8_t seen = kMarkerVisible, found = kMarkerVisible | kMarkerCanTravel;
    host.sendMapMarkers({{sanctuary, found}, {concord, seen}});   // what the host's save has
    pump();
    REQUIRE(aHeard.size() == 1);
    CHECK((aHeard[0] == MapMarkers{kHostPlayer, {{sanctuary, found}, {concord, seen}}}));
    CHECK(hostHeard.empty());

    // A guest tells its own: only what is new for the party goes on (Concord can now be
    // travelled to, Lexington is new; Sanctuary everyone has).
    a.sendMapMarkers({{sanctuary, found}, {concord, found}, {lexington, seen}, {0, found}, {0x1234, 0}});
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == MapMarkers{a.playerId(), {{concord, found}, {lexington, seen}}}));
    REQUIRE(bHeard.size() == 2);
    CHECK(bHeard[1] == hostHeard[0]);
    CHECK(aHeard.size() == 1);               // not back to who told it

    host.sendMapMarkers({{lexington, seen}}); // no news: nothing goes out
    pump();
    CHECK(aHeard.size() == 1);
    CHECK(bHeard.size() == 2);

    c.join("host");                           // a late joiner gets the party's whole map
    pump();
    REQUIRE(cHeard.size() == 1);
    CHECK(cHeard[0].player == kNoPlayer);
    auto got = cHeard[0].markers;
    std::sort(got.begin(), got.end(), [](const MarkerState& x, const MarkerState& y) { return x.ref < y.ref; });
    CHECK((got == std::vector<MarkerState>{{sanctuary, found}, {concord, found}, {lexington, seen}}));

    // More than one message's worth is split, never cut.
    std::vector<MarkerState> many;
    for (std::uint32_t i = 0; i < 450; ++i) many.push_back({0x00100000 + i, found});
    host.sendMapMarkers(many);
    pump();
    std::size_t total = 0;
    for (std::size_t i = 1; i < cHeard.size(); ++i) total += cHeard[i].markers.size();
    CHECK(total == 450);

    const auto back = decode(encode(MapMarkers{3, {{concord, found}}}));
    REQUIRE(back.has_value());
    CHECK((std::get<MapMarkers>(*back) == MapMarkers{3, {{concord, found}}}));
    CHECK(isReliable(MapMarkers{}));
}

TEST_CASE("fx, limbs, mutations: a player's light and chems, limbs shot off and a mutated legendary reach everyone") {
    std::vector<PlayerFx> hostFx, aFx, bFx, cFx;
    std::vector<LimbsOff> hostLimbs, aLimbs, bLimbs, cLimbs;
    std::vector<Mutation> aMut, bMut, cMut;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onPlayerFx = [&](const PlayerFx& f) { hostFx.push_back(f); };
    aCb.onPlayerFx = [&](const PlayerFx& f) { aFx.push_back(f); };
    bCb.onPlayerFx = [&](const PlayerFx& f) { bFx.push_back(f); };
    cCb.onPlayerFx = [&](const PlayerFx& f) { cFx.push_back(f); };
    hostCb.onLimbsOff = [&](const LimbsOff& l) { hostLimbs.push_back(l); };
    aCb.onLimbsOff = [&](const LimbsOff& l) { aLimbs.push_back(l); };
    bCb.onLimbsOff = [&](const LimbsOff& l) { bLimbs.push_back(l); };
    cCb.onLimbsOff = [&](const LimbsOff& l) { cLimbs.push_back(l); };
    aCb.onMutation = [&](const Mutation& m) { aMut.push_back(m); };
    bCb.onMutation = [&](const Mutation& m) { bMut.push_back(m); };
    cCb.onMutation = [&](const Mutation& m) { cMut.push_back(m); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t jet = 0x000366C5, psycho = 0x0003377D, raider = 0x0001E2E2, ghoul = 0xFF001234;
    // A guest switches its light on and takes Jet: the host and the other guest hear it, as that guest's.
    a.sendPlayerFx(true, 0.5f, {jet});
    pump();
    REQUIRE(hostFx.size() == 1);
    CHECK((hostFx[0] == PlayerFx{a.playerId(), true, 0.5f, {jet}}));
    CHECK(aFx.empty());
    REQUIRE(bFx.size() == 1);
    CHECK((bFx[0] == PlayerFx{a.playerId(), true, 0.5f, {jet}}));
    // The host's own; a slowdown out of bounds is brought back in.
    host.sendPlayerFx(false, 0.0f, {psycho});
    pump();
    REQUIRE(aFx.size() == 1);
    CHECK((aFx[0] == PlayerFx{kHostPlayer, false, kMinSlow, {psycho}}));

    // Limbs: the head (bit 1) comes off in a guest's game; then the host's game sees head and
    // left arm (bit 6) off: only the arm is news. The same head again is no news at all.
    a.sendLimbsOff(raider, 1u << 1);
    pump();
    REQUIRE(hostLimbs.size() == 1);
    CHECK((hostLimbs[0] == LimbsOff{a.playerId(), raider, 1u << 1}));
    REQUIRE(bLimbs.size() == 1);
    CHECK(aLimbs.empty());
    host.sendLimbsOff(raider, (1u << 1) | (1u << 6));
    b.sendLimbsOff(raider, 1u << 1);
    b.sendLimbsOff(ghoul, 0);
    pump();
    CHECK(hostLimbs.size() == 1);
    REQUIRE(aLimbs.size() == 1);
    CHECK((aLimbs[0] == LimbsOff{kHostPlayer, raider, 1u << 6}));
    CHECK(bLimbs.size() == 2);

    // The host's legendary mutates: told once.
    host.sendMutation(ghoul, 0x001FA245);
    host.sendMutation(ghoul, 0x001FA245);
    pump();
    REQUIRE(aMut.size() == 1);
    CHECK((aMut[0] == Mutation{ghoul, 0x001FA245}));
    CHECK(bMut.size() == 1);

    // Who joins later hears how things stand: both players' effects, the limbs' sum, the mutation.
    c.join("host");
    pump();
    REQUIRE(cFx.size() == 2);
    CHECK(std::any_of(cFx.begin(), cFx.end(), [&](const PlayerFx& f) { return f == PlayerFx{a.playerId(), true, 0.5f, {jet}}; }));
    CHECK(std::any_of(cFx.begin(), cFx.end(), [&](const PlayerFx& f) { return f.player == kHostPlayer && !f.light; }));
    REQUIRE(cLimbs.size() == 1);
    CHECK((cLimbs[0] == LimbsOff{kNoPlayer, raider, (1u << 1) | (1u << 6)}));
    REQUIRE(cMut.size() == 1);

    const auto fx = decode(encode(PlayerFx{2, true, 0.25f, {jet, psycho}}));
    REQUIRE(fx.has_value());
    CHECK((std::get<PlayerFx>(*fx) == PlayerFx{2, true, 0.25f, {jet, psycho}}));
    const auto limbs = decode(encode(LimbsOff{1, ghoul, 0x42}));
    REQUIRE(limbs.has_value());
    CHECK((std::get<LimbsOff>(*limbs) == LimbsOff{1, ghoul, 0x42}));
    const auto mut = decode(encode(Mutation{ghoul, 7}));
    REQUIRE(mut.has_value());
    CHECK((std::get<Mutation>(*mut) == Mutation{ghoul, 7}));
    CHECK(isReliable(PlayerFx{}));
    CHECK(isReliable(LimbsOff{}));
    CHECK(isReliable(Mutation{}));
}

TEST_CASE("status, combat effects: a player's crippled limbs, radiation and perks are kept for late joiners; staggers, perks and weapon hits are passed on once") {
    std::vector<PlayerStatus> hostSt, aSt, bSt, cSt;
    std::vector<CombatFx> hostFx, aFx, bFx, cFx;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onPlayerStatus = [&](const PlayerStatus& s) { hostSt.push_back(s); };
    aCb.onPlayerStatus = [&](const PlayerStatus& s) { aSt.push_back(s); };
    bCb.onPlayerStatus = [&](const PlayerStatus& s) { bSt.push_back(s); };
    cCb.onPlayerStatus = [&](const PlayerStatus& s) { cSt.push_back(s); };
    hostCb.onCombatFx = [&](const CombatFx& f) { hostFx.push_back(f); };
    aCb.onCombatFx = [&](const CombatFx& f) { aFx.push_back(f); };
    bCb.onCombatFx = [&](const CombatFx& f) { bFx.push_back(f); };
    cCb.onCombatFx = [&](const CombatFx& f) { cFx.push_back(f); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t jetAddiction = 0x0004BAE1, infection = 0x00000890, toughness = 0x0004A0AB, ricochet = 0x001D247C;
    const std::uint32_t raider = 0x0001E2E2, bulletBlast = 0x001E73BB, burn = 0x001B88D2, bloodyMess = 0x0004A0BB;
    // A guest breaks a leg and picks up rads: the host and the other guest hear it as that
    // guest's, with the numbers brought into bounds; the guest itself hears nothing back.
    PlayerStatus hurt;
    hurt.player = 9;  // a guest can't speak for someone else
    hurt.crippled = kLimbLeftLeg | 0x80;
    hurt.rads = 5000;
    hurt.addictions = {jetAddiction};
    hurt.illnesses = {infection};
    hurt.perks = {toughness, ricochet};
    a.sendPlayerStatus(hurt);
    pump();
    PlayerStatus want = hurt;
    want.player = a.playerId();
    want.crippled = kLimbLeftLeg;
    want.rads = kMaxRads;
    REQUIRE(hostSt.size() == 1);
    CHECK((hostSt[0] == want));
    REQUIRE(bSt.size() == 1);
    CHECK((bSt[0] == want));
    CHECK(aSt.empty());
    // The host's own.
    PlayerStatus hostOwn;
    hostOwn.rads = 120;
    host.sendPlayerStatus(hostOwn);
    pump();
    REQUIRE(aSt.size() == 1);
    CHECK(aSt[0].player == kHostPlayer);
    CHECK(aSt[0].rads == 120);
    CHECK(hostSt.size() == 1);

    // A guest is staggered; its explosive bullet goes off and sets a raider on fire; its
    // Bloody Mess goes off. Each is passed on once, as that guest's.
    CombatFx stagger;
    stagger.kind = CombatFxKind::Stagger;
    stagger.dir = {0.5f, 0, 0};
    stagger.amount = 0.75f;
    a.sendCombatFx(stagger);
    CombatFx hit;
    hit.kind = CombatFxKind::WeaponHit;
    hit.form = bulletBlast;
    hit.target = raider;
    hit.pos = {100, 200, 300};
    hit.extra = {burn};
    a.sendCombatFx(hit);
    CombatFx perk;
    perk.kind = CombatFxKind::Perk;
    perk.form = bloodyMess;
    perk.target = raider;
    a.sendCombatFx(perk);
    pump();
    REQUIRE(hostFx.size() == 3);
    stagger.player = hit.player = perk.player = a.playerId();
    CHECK((hostFx[0] == stagger));
    CHECK((hostFx[1] == hit));
    CHECK((hostFx[2] == perk));
    REQUIRE(bFx.size() == 3);
    CHECK((bFx[1] == hit));
    CHECK(aFx.empty());
    // The host's own knockdown reaches every guest.
    CombatFx down;
    down.kind = CombatFxKind::Knockdown;
    down.dir = {0, 1, 0};
    down.amount = 3;
    host.sendCombatFx(down);
    pump();
    REQUIRE(aFx.size() == 1);
    CHECK(aFx[0].player == kHostPlayer);
    CHECK(aFx[0].kind == CombatFxKind::Knockdown);
    CHECK(bFx.size() == 4);
    // Ones that say nothing are not sent at all: a perk with no perk, a hit with nothing
    // set off, a number that is no number, a kind nobody knows.
    CombatFx empty;
    empty.kind = CombatFxKind::Perk;
    a.sendCombatFx(empty);
    empty.kind = CombatFxKind::WeaponHit;
    a.sendCombatFx(empty);
    CombatFx bad = stagger;
    bad.amount = std::numeric_limits<float>::quiet_NaN();
    a.sendCombatFx(bad);
    bad = stagger;
    bad.kind = static_cast<CombatFxKind>(77);
    host.sendCombatFx(bad);
    pump();
    CHECK(hostFx.size() == 3);
    CHECK(bFx.size() == 4);
    CHECK(aFx.size() == 1);

    // Who joins later hears how both players are, and none of the events it missed.
    c.join("host");
    pump();
    REQUIRE(cSt.size() == 2);
    CHECK(std::any_of(cSt.begin(), cSt.end(), [&](const PlayerStatus& s) { return s == want; }));
    CHECK(std::any_of(cSt.begin(), cSt.end(), [&](const PlayerStatus& s) { return s.player == kHostPlayer && s.rads == 120; }));
    CHECK(cFx.empty());
    // A guest who leaves is forgotten.
    a.leave();
    pump();
    std::vector<PlayerStatus> dSt;
    SessionCallbacks dCb;
    dCb.onPlayerStatus = [&](const PlayerStatus& s) { dSt.push_back(s); };
    auto dNet = makeLoopbackTransport(hub);
    ClientSession e(*dNet, cfg("E", 7), dCb);
    e.join("host");
    for (int i = 0; i < 3; ++i) {
        ++now;
        host.update(now);
        e.update(now);
    }
    REQUIRE(dSt.size() == 1);
    CHECK(dSt[0].player == kHostPlayer);

    const auto st = decode(encode(want));
    REQUIRE(st.has_value());
    CHECK((std::get<PlayerStatus>(*st) == want));
    const auto fx = decode(encode(hit));
    REQUIRE(fx.has_value());
    CHECK((std::get<CombatFx>(*fx) == hit));
    CHECK(isReliable(PlayerStatus{}));
    CHECK(isReliable(CombatFx{}));
}

TEST_CASE("factions: a bounty or a faction turned hostile in one game is the same for the whole party, also for who joins later") {
    std::vector<FactionState> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onFactionState = [&](const FactionState& f) { hostHeard.push_back(f); };
    aCb.onFactionState = [&](const FactionState& f) { aHeard.push_back(f); };
    bCb.onFactionState = [&](const FactionState& f) { bHeard.push_back(f); };
    cCb.onFactionState = [&](const FactionState& f) { cHeard.push_back(f); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t town = 0x00002CB4, bos = 0x0005DE41, players = 0x0001C21C;
    // A guest is seen stealing: a bounty of 25 with the town's guards.
    a.sendFactionState(FactionState{kNoPlayer, town, 0, 0, 0, 25, 0});
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == FactionState{a.playerId(), town, 0, 0, 0, 25, 0}));
    CHECK(aHeard.empty());                   // not back to who did it
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0] == hostHeard[0]));

    // The host attacks a guard (the bounty grows), and a quest sets a faction against the players.
    host.sendFactionState(FactionState{kNoPlayer, town, 0, FactionState::kEnemy, 1000, 25, 0});
    host.sendFactionState(FactionState{kNoPlayer, bos, players, 0, 0, 0, 1});
    host.sendFactionState(FactionState{kNoPlayer, 0, 0, 0, 0, 0, 0});        // no faction: not sent
    host.sendFactionState(FactionState{kNoPlayer, bos, players, 0, 0, 0, 9}); // no such reaction: not sent
    pump();
    CHECK(hostHeard.size() == 1);
    REQUIRE(aHeard.size() == 2);
    CHECK((aHeard[0] == FactionState{kHostPlayer, town, 0, FactionState::kEnemy, 1000, 25, 0}));
    CHECK((aHeard[1] == FactionState{kHostPlayer, bos, players, 0, 0, 0, 1}));
    CHECK(bHeard.size() == 3);

    // Who joins later hears how things stand now: one word per faction (and pair), the latest.
    c.join("host");
    pump();
    REQUIRE(cHeard.size() == 2);
    CHECK(std::any_of(cHeard.begin(), cHeard.end(), [&](const FactionState& f) {
        return f == FactionState{kNoPlayer, town, 0, FactionState::kEnemy, 1000, 25, 0};
    }));
    CHECK(std::any_of(cHeard.begin(), cHeard.end(),
                      [&](const FactionState& f) { return f == FactionState{kNoPlayer, bos, players, 0, 0, 0, 1}; }));

    const auto back = decode(encode(FactionState{3, town, bos, 3, 70000, 12, 2}));
    REQUIRE(back.has_value());
    CHECK((std::get<FactionState>(*back) == FactionState{3, town, bos, 3, 70000, 12, 2}));
    CHECK(isReliable(FactionState{}));
}

TEST_CASE("trade: two players put items on the table, both accept, the host says done to both") {
    std::vector<Trade> hostHeard, aHeard, bHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb;
    hostCb.onTrade = [&](const Trade& t) { hostHeard.push_back(t); };
    aCb.onTrade = [&](const Trade& t) { aHeard.push_back(t); };
    bCb.onTrade = [&](const Trade& t) { bHeard.push_back(t); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();
    const auto step = [](PlayerId to, TradeStep s, std::uint16_t rev = 0, std::uint16_t seen = 0,
                         std::vector<ContainerItem> items = {}) {
        Trade t;
        t.to = to;
        t.step = s;
        t.revision = rev;
        t.seen = seen;
        t.items = std::move(items);
        return t;
    };
    const ContainerItem stimpaks{0x00023736, 3, {}};
    const ContainerItem rifle{0x0004F46A, 1, {0x0004F21D, 0x001877FB}};
    const ContainerItem caps{0x0000000F, 120, {}};

    // A guest asks the host; the host agrees.
    a.sendTrade(step(kHostPlayer, TradeStep::Ask));
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK(hostHeard[0].step == TradeStep::Ask);
    CHECK(hostHeard[0].from == a.playerId());
    CHECK(bHeard.empty());                          // nobody else hears a trade
    // B asks A meanwhile: A is busy.
    b.sendTrade(step(a.playerId(), TradeStep::Ask));
    pump();
    REQUIRE(bHeard.size() == 1);
    CHECK(bHeard[0].step == TradeStep::Cancel);
    CHECK(bHeard[0].from == a.playerId());
    host.sendTrade(step(a.playerId(), TradeStep::Agree));
    pump();
    REQUIRE(aHeard.size() == 1);
    CHECK(aHeard[0].step == TradeStep::Agree);
    CHECK(aHeard[0].from == kHostPlayer);

    // Offers; an entry with no count is dropped.
    a.sendTrade(step(kHostPlayer, TradeStep::Offer, 1, 0, {stimpaks, rifle, ContainerItem{0x1234, 0, {}}}));
    host.sendTrade(step(a.playerId(), TradeStep::Offer, 1, 0, {caps}));
    pump();
    REQUIRE(hostHeard.size() == 2);
    CHECK(hostHeard[1].step == TradeStep::Offer);
    CHECK((hostHeard[1].items == std::vector<ContainerItem>{stimpaks, rifle}));
    REQUIRE(aHeard.size() == 2);
    CHECK((aHeard[1].items == std::vector<ContainerItem>{caps}));

    // The guest accepts, then the host lowers its offer: the guest's "ready" is void, and a
    // "ready" from the host that names the guest's old view does not finish the trade.
    a.sendTrade(step(kHostPlayer, TradeStep::Ready, 1, 1));
    pump();
    CHECK(hostHeard.back().step == TradeStep::Ready);
    host.sendTrade(step(a.playerId(), TradeStep::Offer, 2, 0, {ContainerItem{0xF, 20, {}}}));
    host.sendTrade(step(a.playerId(), TradeStep::Ready, 2, 1));
    pump();
    CHECK(aHeard.back().step == TradeStep::Ready);
    for (const auto& t : aHeard) CHECK(t.step != TradeStep::Done);
    for (const auto& t : hostHeard) CHECK(t.step != TradeStep::Done);
    a.sendTrade(step(kHostPlayer, TradeStep::Ready, 1, 1));   // still the old view: dropped
    pump();
    for (const auto& t : aHeard) CHECK(t.step != TradeStep::Done);
    a.sendTrade(step(kHostPlayer, TradeStep::Ready, 1, 2));   // the new one
    pump();
    REQUIRE(aHeard.back().step == TradeStep::Done);
    REQUIRE(hostHeard.back().step == TradeStep::Done);
    CHECK((aHeard.back().items == std::vector<ContainerItem>{ContainerItem{0xF, 20, {}}}));
    CHECK((aHeard.back().gives == std::vector<ContainerItem>{stimpaks, rifle}));
    CHECK((hostHeard.back().items == std::vector<ContainerItem>{stimpaks, rifle}));
    CHECK((hostHeard.back().gives == std::vector<ContainerItem>{ContainerItem{0xF, 20, {}}}));

    // Two guests: both ask each other at once (agreed), then one leaves: cancelled for the other.
    aHeard.clear();
    bHeard.clear();
    a.sendTrade(step(b.playerId(), TradeStep::Ask));
    b.sendTrade(step(a.playerId(), TradeStep::Ask));
    pump();
    CHECK(std::any_of(aHeard.begin(), aHeard.end(), [](const Trade& t) { return t.step == TradeStep::Agree; }));
    CHECK(std::any_of(bHeard.begin(), bHeard.end(), [](const Trade& t) { return t.step == TradeStep::Agree; }));
    b.leave();
    for (int i = 0; i < 4; ++i) pump();
    REQUIRE(!aHeard.empty());
    CHECK(aHeard.back().step == TradeStep::Cancel);
    // A step of a trade that is over closes the sender's window.
    aHeard.clear();
    a.sendTrade(step(kHostPlayer, TradeStep::Offer, 5, 0, {caps}));
    pump();
    REQUIRE(aHeard.size() == 1);
    CHECK(aHeard[0].step == TradeStep::Cancel);

    Trade wire = step(2, TradeStep::Done, 3, 4, {rifle});
    wire.from = 1;
    wire.gives = {caps, stimpaks};
    const auto back = decode(encode(wire));
    REQUIRE(back.has_value());
    CHECK((std::get<Trade>(*back) == wire));
    CHECK(isReliable(Trade{}));
}

TEST_CASE("pings: a mark one player sets reaches every other player") {
    std::vector<PartyPing> hostHeard, aHeard, bHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb;
    hostCb.onPartyPing = [&](const PartyPing& p) { hostHeard.push_back(p); };
    aCb.onPartyPing = [&](const PartyPing& p) { aHeard.push_back(p); };
    bCb.onPartyPing = [&](const PartyPing& p) { bHeard.push_back(p); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    PartyPing enemy{kNoPlayer, PingKind::Enemy, 0x0001A4D7, 0x0000003C, {100.f, -200.f, 30.f}};
    a.sendPartyPing(enemy);
    pump();
    enemy.player = a.playerId();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == enemy));
    CHECK(aHeard.empty());
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0] == enemy));

    host.sendPartyPing(PartyPing{7, PingKind::Clear, 0, 0, {}});
    pump();
    REQUIRE(aHeard.size() == 1);
    CHECK(aHeard[0].player == kHostPlayer);
    CHECK(aHeard[0].kind == PingKind::Clear);
    CHECK(bHeard.size() == 2);

    const auto back = decode(encode(enemy));
    REQUIRE(back.has_value());
    CHECK((std::get<PartyPing>(*back) == enemy));
    auto bytes = encode(enemy);
    bytes[2] = 9;  // no such kind
    CHECK(!decode(bytes).has_value());
}

TEST_CASE("party vote: a guest asks, everyone hears each step, the host breaks the tie, a late joiner can answer") {
    std::vector<PartyVote> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onVote = [&](const PartyVote& v) { hostHeard.push_back(v); };
    aCb.onVote = [&](const PartyVote& v) { aHeard.push_back(v); };
    bCb.onVote = [&](const PartyVote& v) { bHeard.push_back(v); };
    cCb.onVote = [&](const PartyVote& v) { cHeard.push_back(v); };
    auto hostCfg = cfg("Host");
    hostCfg.voteLimit = 600;
    HostSession host(*hostNet, hostCfg, hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&](int rounds = 3) {
        for (int i = 0; i < rounds; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    pump();

    const std::uint32_t massFusion = 0x0015BD39;
    a.askVote(massFusion, 30);          // the guest steps into the relay
    pump();
    REQUIRE(hostHeard.size() == 1);
    REQUIRE(aHeard.size() == 1);
    CHECK((hostHeard[0].step == VoteStep::Open));
    CHECK(hostHeard[0].player == a.playerId());
    CHECK(hostHeard[0].quest == massFusion);
    CHECK(hostHeard[0].stage == 30);
    CHECK(hostHeard[0].yes == 1);
    CHECK((aHeard[0] == hostHeard[0]));
    const auto id = hostHeard[0].id;

    b.join("host");                     // joins while the vote is open
    pump();
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0].step == VoteStep::Open));
    CHECK(bHeard[0].id == id);
    b.castVote(id, false);
    pump();
    CHECK((hostHeard.back().step == VoteStep::Cast));
    CHECK(hostHeard.back().player == b.playerId());
    CHECK(hostHeard.back().no == 1);

    host.castVote(id, false);           // 1 yes, 2 no
    pump();
    REQUIRE((hostHeard.back().step == VoteStep::Closed));
    CHECK(hostHeard.back().value == 0);
    CHECK_FALSE(hostHeard.back().tie);
    CHECK((aHeard.back() == hostHeard.back()));
    CHECK((bHeard.back() == hostHeard.back()));

    // Asked again: this time nobody but the host answers; 1 yes (the asker) against the
    // host's no is a tie, which the host's vote decides.
    a.askVote(massFusion, 30);
    pump();
    const auto id2 = hostHeard.back().id;
    CHECK(id2 != id);
    host.castVote(id2, false);
    pump();
    CHECK((hostHeard.back().step == VoteStep::Cast));
    pump(600);                          // the time runs out; B never answered
    REQUIRE((aHeard.back().step == VoteStep::Closed));
    CHECK(aHeard.back().value == 0);
    CHECK(aHeard.back().tie);

    // A guest cannot close a vote by itself: a forged "closed, yes" from a modified client
    // goes nowhere, and the vote runs on until everyone has answered.
    a.askVote(massFusion, 30);
    pump();
    const auto id3 = hostHeard.back().id;
    auto raw = makeLoopbackTransport(hub);
    ConnId rc = raw->connect("host");
    raw->send(rc, encode(Hello{kProtocolVersion, "1.11.240", "0.1.0", 7, "Cheater"}), Channel::Reliable);
    pump();
    PartyVote forged;
    forged.player = kHostPlayer;
    forged.step = VoteStep::Closed;
    forged.id = id3;
    forged.quest = massFusion;
    forged.stage = 30;
    forged.value = 1;
    const auto heardBefore = bHeard.size();
    raw->send(rc, encode(forged), Channel::Reliable);
    pump();
    CHECK(bHeard.size() == heardBefore);
    raw->disconnect(rc);
    pump();
    host.castVote(id3, true);
    b.castVote(id3, true);
    pump();
    REQUIRE((bHeard.back().step == VoteStep::Closed));
    CHECK(bHeard.back().value == 1);
    CHECK(bHeard.back().yes == 3);

    // What the party said yes to stays said: the host's own game asking is answered at once.
    host.askVote(massFusion, 30);
    REQUIRE((hostHeard.back().step == VoteStep::Closed));
    CHECK(hostHeard.back().value == 1);
    CHECK(hostHeard.back().player == kHostPlayer);

    PartyVote sample;
    sample.player = 2;
    sample.step = VoteStep::Closed;
    sample.id = 7;
    sample.quest = massFusion;
    sample.stage = 30;
    sample.value = 1;
    sample.yes = 2;
    sample.no = 1;
    sample.seconds = 60;
    sample.tie = true;
    const auto back = decode(encode(sample));
    REQUIRE(back.has_value());
    CHECK((std::get<PartyVote>(*back) == sample));
    CHECK(isReliable(PartyVote{}));
    auto bad = encode(sample);
    bad[2] = 9;                          // not a step
    CHECK_FALSE(decode(bad).has_value());
}

TEST_CASE("allies: a calmed creature is everyone's, wishes about a companion reach only the host, who can't die is the host's word") {
    std::vector<AllyEvent> hostHeard, aHeard, bHeard, cHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onAllyEvent = [&](const AllyEvent& e) { hostHeard.push_back(e); };
    aCb.onAllyEvent = [&](const AllyEvent& e) { aHeard.push_back(e); };
    bCb.onAllyEvent = [&](const AllyEvent& e) { bHeard.push_back(e); };
    cCb.onAllyEvent = [&](const AllyEvent& e) { cHeard.push_back(e); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t molerat = 0xFF001234, dogmeat = 0x0001D162, preston = 0x0001A4D7, calm = 0x000ABCDE, effect = 0x000ABCDF;
    // A guest calms a creature: the host and the other guest hear it, with the guest's id.
    a.sendAllyEvent({kNoPlayer, AllyKind::Effect, molerat, calm, effect, 1, {}});
    pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == AllyEvent{a.playerId(), AllyKind::Effect, molerat, calm, effect, 1, {}}));
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0] == hostHeard[0]));
    CHECK(aHeard.empty());

    // Wishes are for the host only; a guest can't say who is essential or what a companion carries.
    a.sendAllyEvent({kNoPlayer, AllyKind::Follow, dogmeat, 0, 0, 1, {}});
    a.sendAllyEvent({kNoPlayer, AllyKind::Inventory, dogmeat, 0, 0, 0, {}});
    a.sendAllyEvent({kNoPlayer, AllyKind::Standing, preston, 0, 0, 0, {}});
    a.sendAllyEvent({kNoPlayer, AllyKind::Inventory, dogmeat, 0, 0, 1, {{0x0000000F, 500}}});
    a.sendAllyEvent({kNoPlayer, AllyKind::Effect, 0, calm, effect, 1, {}});
    pump();
    REQUIRE(hostHeard.size() == 3);
    CHECK((hostHeard[1] == AllyEvent{a.playerId(), AllyKind::Follow, dogmeat, 0, 0, 1, {}}));
    CHECK((hostHeard[2] == AllyEvent{a.playerId(), AllyKind::Inventory, dogmeat, 0, 0, 0, {}}));
    CHECK(bHeard.size() == 1);
    CHECK(aHeard.empty());

    // The host's answers go to everyone.
    host.sendAllyEvent({kNoPlayer, AllyKind::Follow, dogmeat, a.playerId(), 0, 1, {}});
    host.sendAllyEvent({kNoPlayer, AllyKind::Inventory, dogmeat, a.playerId(), 0, 1, {{0x0000000F, 12}, {0x00023736, 2}}});
    host.sendAllyEvent({kNoPlayer, AllyKind::Standing, preston, 0, 0, 2, {}});
    pump();
    REQUIRE(aHeard.size() == 3);
    CHECK((aHeard[0] == AllyEvent{kHostPlayer, AllyKind::Follow, dogmeat, a.playerId(), 0, 1, {}}));
    CHECK(aHeard[1].items.size() == 2);
    CHECK((aHeard[2] == AllyEvent{kHostPlayer, AllyKind::Standing, preston, 0, 0, 2, {}}));
    CHECK(bHeard.size() == 4);

    // Who joins later hears who follows whom and who can't die; not the calm, not the items.
    c.join("host");
    pump();
    REQUIRE(cHeard.size() == 2);
    const auto heard = [&](const AllyEvent& e) { return std::find(cHeard.begin(), cHeard.end(), e) != cHeard.end(); };
    CHECK(heard(AllyEvent{kNoPlayer, AllyKind::Follow, dogmeat, a.playerId(), 0, 1, {}}));
    CHECK(heard(AllyEvent{kNoPlayer, AllyKind::Standing, preston, 0, 0, 2, {}}));
    // A companion that went back to the host is no news later.
    host.sendAllyEvent({kNoPlayer, AllyKind::Follow, dogmeat, a.playerId(), 0, 0, {}});
    pump();

    const AllyEvent full{3, AllyKind::Inventory, dogmeat, 2, 0, 1, {{0x0000000F, 12}, {0x00023736, -2}}};
    const auto back = decode(encode(full));
    REQUIRE(back.has_value());
    CHECK((std::get<AllyEvent>(*back) == full));
    auto bad = encode(AllyEvent{3, AllyKind::Standing, preston, 0, 0, 2, {}});
    bad[2] = 9;  // no such kind
    CHECK(!decode(bad).has_value());
    CHECK(isReliable(AllyEvent{}));
}

TEST_CASE("hazards: a fire one game sees appear is told to every other game") {
    std::vector<HazardSpawn> hostHeard, aHeard, bHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb;
    hostCb.onHazard = [&](const HazardSpawn& h) { hostHeard.push_back(h); };
    aCb.onHazard = [&](const HazardSpawn& h) { aHeard.push_back(h); };
    bCb.onHazard = [&](const HazardSpawn& h) { bHeard.push_back(h); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    HazardSpawn fire;
    fire.player = 9;  // a guest can't speak for someone else
    fire.number = 1;
    fire.base = 0x0010C3C7u;
    fire.area = 0;
    fire.pos = {-81600.0f, 88500.0f, 7800.0f};
    fire.radius = 150.0f;
    fire.lifetime = 12.5f;
    a.sendHazard(fire);
    pump();
    fire.player = a.playerId();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == fire));
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0] == fire));
    CHECK(aHeard.empty());  // not back to whoever said it

    HazardSpawn gas = fire;
    gas.number = 2;
    gas.area = 0x0001F3A4u;
    host.sendHazard(gas);
    pump();
    gas.player = kHostPlayer;
    REQUIRE(aHeard.size() == 1);
    CHECK((aHeard[0] == gas));
    REQUIRE(bHeard.size() == 2);
    CHECK(hostHeard.size() == 1);

    // Nothing without a number or a record, nothing with a broken place.
    HazardSpawn bad = fire;
    bad.number = 0;
    a.sendHazard(bad);
    bad = fire;
    bad.base = 0;
    host.sendHazard(bad);
    bad = fire;
    bad.pos.x = std::numeric_limits<float>::quiet_NaN();
    a.sendHazard(bad);
    pump();
    CHECK(hostHeard.size() == 1);
    CHECK(bHeard.size() == 2);
    CHECK_FALSE(decode(encode(bad)).has_value());

    const auto back = decode(encode(gas));
    REQUIRE(back.has_value());
    CHECK((std::get<HazardSpawn>(*back) == gas));
    CHECK(isReliable(HazardSpawn{}));
}

TEST_CASE("suit wear and papers: a player's power armor and the holotapes and notes found reach everyone, also who joins later") {
    std::vector<SuitWear> hostWear, aWear, bWear, cWear;
    std::vector<Paper>    hostPaper, aPaper, bPaper, cPaper;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb, cCb;
    hostCb.onSuitWear = [&](const SuitWear& w) { hostWear.push_back(w); };
    aCb.onSuitWear = [&](const SuitWear& w) { aWear.push_back(w); };
    bCb.onSuitWear = [&](const SuitWear& w) { bWear.push_back(w); };
    cCb.onSuitWear = [&](const SuitWear& w) { cWear.push_back(w); };
    hostCb.onPaper = [&](const Paper& p) { hostPaper.push_back(p); };
    aCb.onPaper = [&](const Paper& p) { aPaper.push_back(p); };
    bCb.onPaper = [&](const Paper& p) { bPaper.push_back(p); };
    cCb.onPaper = [&](const Paper& p) { cPaper.push_back(p); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub), cNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A", 7), aCb), b(*bNet, cfg("B", 7), bCb), c(*cNet, cfg("C", 7), cCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
            c.update(now);
        }
    };
    a.join("host");
    b.join("host");
    pump();

    const std::uint32_t helmet = 0x00154ABD, torso = 0x00154AC2, tape = 0x000F7437, note = 0x0001D0F5, tapeRef = 0x000F7440;
    // A guest in a suit, jetpack firing, core at 43%: told as that guest's, whatever it claims.
    a.sendSuitWear(SuitWear{kHostPlayer, true, true, 43, {helmet, torso}});
    pump();
    REQUIRE(hostWear.size() == 1);
    CHECK((hostWear[0] == SuitWear{a.playerId(), true, true, 43, {helmet, torso}}));
    CHECK(aWear.empty());
    REQUIRE(bWear.size() == 1);
    CHECK((bWear[0] == hostWear[0]));
    // Its helmet breaks; a charge out of bounds counts as not known.
    a.sendSuitWear(SuitWear{a.playerId(), true, false, 180, {torso}});
    host.sendSuitWear(SuitWear{kNoPlayer, true, false, 0, {helmet}});
    pump();
    REQUIRE(bWear.size() == 3);
    CHECK((hostWear[1] == SuitWear{a.playerId(), true, false, kNoCore, {torso}}));
    REQUIRE(aWear.size() == 1);
    CHECK((aWear[0] == SuitWear{kHostPlayer, true, false, 0, {helmet}}));

    // A guest picks a holotape up from the world: everyone hears it once. The other guest
    // picking up its own world copy of the same record is no news; a second world copy is.
    a.sendPaper(tape, PaperWhat::Found, tapeRef);
    pump();
    REQUIRE(hostPaper.size() == 1);
    CHECK((hostPaper[0] == Paper{a.playerId(), tape, tapeRef, PaperWhat::Found}));
    REQUIRE(bPaper.size() == 1);
    CHECK(aPaper.empty());
    b.sendPaper(tape, PaperWhat::Found, tapeRef);
    b.sendPaper(tape, PaperWhat::Found, 0);
    b.sendPaper(0, PaperWhat::Found, 0);
    pump();
    CHECK(hostPaper.size() == 1);
    CHECK(aPaper.empty());
    b.sendPaper(tape, PaperWhat::Found, tapeRef + 1);
    pump();
    CHECK(hostPaper.size() == 2);
    CHECK(aPaper.size() == 1);
    // The host's save had a note before the session; it plays the tape, twice.
    CHECK(host.sendPaper(note, PaperWhat::Found, true));
    CHECK_FALSE(host.sendPaper(note, PaperWhat::Found, true));
    CHECK(host.sendPaper(tape, PaperWhat::Read));
    CHECK_FALSE(host.sendPaper(tape, PaperWhat::Read));
    pump();
    REQUIRE(aPaper.size() == 3);
    CHECK((aPaper[1] == Paper{kNoPlayer, note, 0, PaperWhat::Found}));
    CHECK((aPaper[2] == Paper{kHostPlayer, tape, 0, PaperWhat::Read}));
    CHECK(host.papersKept() == 4);

    // Who joins later hears how the suits stand and gets every paper, from nobody in particular.
    c.join("host");
    pump();
    REQUIRE(cWear.size() == 2);
    CHECK(std::any_of(cWear.begin(), cWear.end(), [&](const SuitWear& w) { return w == SuitWear{a.playerId(), true, false, kNoCore, {torso}}; }));
    CHECK(std::any_of(cWear.begin(), cWear.end(), [&](const SuitWear& w) { return w.player == kHostPlayer && w.core == 0; }));
    REQUIRE(cPaper.size() == 4);
    CHECK(std::all_of(cPaper.begin(), cPaper.end(), [](const Paper& p) { return p.player == kNoPlayer; }));
    CHECK((cPaper[0] == Paper{kNoPlayer, tape, tapeRef, PaperWhat::Found}));
    CHECK((cPaper[3] == Paper{kNoPlayer, tape, 0, PaperWhat::Read}));
    // A player who leaves takes its suit off the list.
    a.leave();
    pump();
    std::vector<SuitWear> dWear;
    SessionCallbacks dCb;
    dCb.onSuitWear = [&](const SuitWear& w) { dWear.push_back(w); };
    auto dNet = makeLoopbackTransport(hub);
    ClientSession d(*dNet, cfg("D", 7), dCb);
    d.join("host");
    for (int i = 0; i < 3; ++i) {
        pump();
        d.update(now);
    }
    REQUIRE(dWear.size() == 1);  // only the host's
    CHECK(dWear[0].player == kHostPlayer);

    const auto wear = decode(encode(SuitWear{2, true, true, 99, {helmet, torso}}));
    REQUIRE(wear.has_value());
    CHECK((std::get<SuitWear>(*wear) == SuitWear{2, true, true, 99, {helmet, torso}}));
    const auto paper = decode(encode(Paper{1, tape, tapeRef, PaperWhat::Read}));
    REQUIRE(paper.has_value());
    CHECK((std::get<Paper>(*paper) == Paper{1, tape, tapeRef, PaperWhat::Read}));
    auto bad = encode(Paper{1, tape, tapeRef, PaperWhat::Read});
    bad.back() = 9;
    CHECK_FALSE(decode(bad).has_value());
    CHECK(isReliable(SuitWear{}));
    CHECK(isReliable(Paper{}));
}
