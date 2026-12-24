// Enemy levels, area resets, deaths where the host was not looking, and whose game runs a
// far-off area (ZoneStates, PlaceStates, NpcLoot, ActorFate, Stewards, NpcClaim).
#include <doctest/doctest.h>

#include <memory>
#include <optional>

#include "wp/session.h"
#include "wp/stewards.h"

using namespace wp;

namespace {
SessionConfig named(const std::string& name) {
    SessionConfig c;
    c.playerName = name;
    c.loadOrderHash = 7;
    return c;
}

struct Rig {
    std::shared_ptr<LoopbackHub> hub = makeLoopbackHub();
    std::unique_ptr<ITransport> ht = makeLoopbackTransport(hub), at = makeLoopbackTransport(hub), bt = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb;
    std::optional<HostSession>   host;
    std::optional<ClientSession> a, b;
    Tick tick = 0;

    void startHost() {
        host.emplace(*ht, named("Host"), hostCb);
        REQUIRE(host->start(27015));
    }
    void joinA() {
        a.emplace(*at, named("A"), aCb);
        a->join("host");
        pump(6);
        REQUIRE(a->state() == ClientSession::State::InSession);
    }
    void joinB() {
        b.emplace(*bt, named("B"), bCb);
        b->join("host");
        pump(6);
        REQUIRE(b->state() == ClientSession::State::InSession);
    }
    void start() {
        startHost();
        joinA();
        joinB();
    }
    void pump(int n = 3) {
        for (int i = 0; i < n; ++i) {
            ++tick;
            host->update(tick);
            if (a) a->update(tick);
            if (b) b->update(tick);
        }
    }
    void place(Vec3 hostAt, Vec3 aAt, Vec3 bAt) {
        ActorState s;
        s.tick = tick;
        s.id = host->avatar();
        s.pos = hostAt;
        host->publish(s);
        s.id = a->avatar();
        s.pos = aAt;
        a->publish(s);
        s.id = b->avatar();
        s.pos = bAt;
        b->publish(s);
        pump(kTickRate + 5);  // past the next election
    }
};
}  // namespace

TEST_CASE("stewards: together means the same area and close; the host's game wins, else the lowest number") {
    using stewards::Where;
    const std::uint32_t commonwealth = 0x3C, cellar = 0x1234;
    // Everyone in one spot: the host's game runs it all.
    auto who = stewards::elect({{0, commonwealth, {0, 0, 0}, true}, {1, commonwealth, {500, 0, 0}, true}, {2, commonwealth, {900, 0, 0}, true}}, {});
    CHECK((who == std::vector<Steward>{{0, 0}, {1, 0}, {2, 0}}));
    // Two guests far off together: the lower number's game runs their place.
    who = stewards::elect({{0, commonwealth, {0, 0, 0}, true}, {2, commonwealth, {90000, 0, 0}, true}, {1, commonwealth, {91000, 0, 0}, true}}, who);
    CHECK((who == std::vector<Steward>{{0, 0}, {1, 1}, {2, 1}}));
    // The same spot on the map in another area is not together.
    who = stewards::elect({{0, commonwealth, {0, 0, 0}, true}, {1, cellar, {10, 0, 0}, true}}, {});
    CHECK((who == std::vector<Steward>{{0, 0}, {1, 1}}));
    // A chain: the host near 1, 1 near 2, the host far from 2: one group.
    who = stewards::elect({{0, commonwealth, {0, 0, 0}, true}, {1, commonwealth, {8000, 0, 0}, true}, {2, commonwealth, {16000, 0, 0}, true}}, {});
    CHECK((who == std::vector<Steward>{{0, 0}, {1, 0}, {2, 0}}));
    // Nothing known about where a guest is: it stands alone.
    who = stewards::elect({{0, commonwealth, {0, 0, 0}, true}, {1, 0, {}, false}}, {});
    CHECK((who == std::vector<Steward>{{0, 0}, {1, 1}}));
    CHECK(stewards::stewardOf(who, 1) == 1);
    CHECK(stewards::stewardOf(who, 3) == kHostPlayer);
}

TEST_CASE("stewards: a pair at the edge of the range does not flip back and forth") {
    const std::uint32_t w = 0x3C;
    const stewards::Rules rules{9000.f, 12000.f};
    std::vector<Steward> who;
    const auto at = [&](float d) {
        who = stewards::elect({{0, w, {0, 0, 0}, true}, {1, w, {d, 0, 0}, true}}, who, rules);
        return stewards::stewardOf(who, 1);
    };
    CHECK(at(10000.f) == 1);   // apart, and not yet clearly close
    CHECK(at(8900.f) == 0);    // close: together
    CHECK(at(10000.f) == 0);   // drifting out a little: still together
    CHECK(at(11900.f) == 0);
    CHECK(at(12100.f) == 1);   // clearly apart
    CHECK(at(10000.f) == 1);   // and stays apart until clearly close again
}

TEST_CASE("zones and cleared places: the host's are told once, again when they change, and to who joins later") {
    Rig r;
    std::vector<ZoneStates>  aZones;
    std::vector<PlaceStates> aPlaces;
    r.aCb.onZones = [&](const ZoneStates& z) { aZones.push_back(z); };
    r.aCb.onPlaces = [&](const PlaceStates& p) { aPlaces.push_back(p); };
    r.startHost();
    const ZoneInfo corvega{0x000A1B2C, 12, 100, 90, 0}, concord{0x000A1B2D, 0, 0, 0, 0};
    // Before anyone is here: kept.
    CHECK(r.host->sendZones(14, 500, {corvega, concord}) == 2);
    CHECK(r.host->sendPlaces({{0x00024FAB, true}, {0x00024FAC, false}}) == 2);
    r.joinA();
    REQUIRE(aZones.size() == 1);
    CHECK(aZones[0].hostLevel == 14);
    CHECK(aZones[0].zones.size() == 2);
    REQUIRE(aPlaces.size() == 1);
    CHECK(aPlaces[0].places.size() == 2);
    // The same again is no news.
    CHECK(r.host->sendZones(14, 501, {corvega, concord}) == 0);
    CHECK(r.host->sendPlaces({{0x00024FAB, true}}) == 0);
    r.pump();
    CHECK(aZones.size() == 1);
    // The host walked into Concord: its zone is locked now.
    ZoneInfo locked = concord;
    locked.level = 14;
    locked.attach = 502;
    CHECK(r.host->sendZones(14, 502, {corvega, locked}) == 1);
    CHECK(r.host->sendPlaces({{0x00024FAC, true}}) == 1);
    r.pump();
    REQUIRE(aZones.size() == 2);
    CHECK((aZones[1].zones == std::vector<ZoneInfo>{locked}));
    REQUIRE(aPlaces.size() == 2);
    CHECK((aPlaces[1].places == std::vector<PlaceState>{{0x00024FAC, true}}));
    // The host levelled up: told even with no zone changed.
    CHECK(r.host->sendZones(15, 503, {corvega, locked}) == 0);
    r.pump();
    REQUIRE(aZones.size() == 3);
    CHECK(aZones[2].hostLevel == 15);
    CHECK(aZones[2].zones.empty());

    const auto z = decode(encode(ZoneStates{15, 503, {corvega, locked}}));
    REQUIRE(z);
    CHECK((std::get<ZoneStates>(*z) == ZoneStates{15, 503, {corvega, locked}}));
    const auto p = decode(encode(PlaceStates{{{1, true}, {2, false}}}));
    REQUIRE(p);
    CHECK((std::get<PlaceStates>(*p) == PlaceStates{{{1, true}, {2, false}}}));
    CHECK(isReliable(ZoneStates{}));
}

TEST_CASE("fates: a death one game saw is everyone's, once, also for who joins later; a refilled place takes it back") {
    Rig r;
    std::vector<ActorFate> hostHeard, aHeard, bHeard;
    r.hostCb.onFate = [&](const ActorFate& f) { hostHeard.push_back(f); };
    r.aCb.onFate = [&](const ActorFate& f) { aHeard.push_back(f); };
    r.bCb.onFate = [&](const ActorFate& f) { bHeard.push_back(f); };
    r.startHost();
    r.joinA();
    const std::uint32_t raider = 0x0001A2B3, ghoul = 0x0001A2B4;
    r.a->sendFate(raider, true, true);
    r.a->sendFate(raider, true, true);  // said twice: once is enough
    r.pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK((hostHeard[0] == ActorFate{r.a->playerId(), raider, true, true}));
    CHECK(aHeard.empty());              // not back to who said it
    CHECK(r.host->sendFate(ghoul, true, false));
    CHECK_FALSE(r.host->sendFate(ghoul, true, false));
    r.pump();
    REQUIRE(aHeard.size() == 1);
    CHECK((aHeard[0] == ActorFate{kHostPlayer, ghoul, true, false}));
    // B joins later and hears both.
    r.joinB();
    CHECK(bHeard.size() == 2);
    // The ghoul's place refilled in the host's game: it lives again, for everyone.
    CHECK(r.host->sendFate(ghoul, false, false));
    CHECK_FALSE(r.host->sendFate(ghoul, false, false));
    r.pump();
    REQUIRE(aHeard.size() == 2);
    CHECK_FALSE(aHeard[1].dead);
    CHECK(r.host->fates().size() == 1);

    const auto f = decode(encode(ActorFate{2, raider, true, true}));
    REQUIRE(f);
    CHECK((std::get<ActorFate>(*f) == ActorFate{2, raider, true, true}));
    const auto l = decode(encode(NpcLoot{raider, {{0xF, 23, {}}, {0x1234, 1, {7, 9}}}}));
    REQUIRE(l);
    CHECK((std::get<NpcLoot>(*l) == NpcLoot{raider, {{0xF, 23, {}}, {0x1234, 1, {7, 9}}}}));
}

TEST_CASE("stewards in a session: two guests far from the host share the lower one's actors; the host takes over when it gets there") {
    Rig r;
    std::vector<Stewards> aSaid;
    std::vector<NpcSpawn> bSpawns;
    std::vector<NetId>    bGone;
    std::vector<NpcGear>  bGear;
    std::vector<HitEvent> aHits;
    r.aCb.onStewards = [&](const Stewards& s) { aSaid.push_back(s); };
    r.bCb.onNpcSpawn = [&](const NpcSpawn& n) { bSpawns.push_back(n); };
    r.bCb.onNpcGone = [&](NetId id) { bGone.push_back(id); };
    r.bCb.onNpcGear = [&](const NpcGear& g) { bGear.push_back(g); };
    r.aCb.onHit = [&](const HitEvent& h) { aHits.push_back(h); };
    r.start();
    const std::uint32_t world = 0x3C, raider = 0x0001A2B3;
    r.host->setArea(world);
    r.a->setArea(world);
    r.b->setArea(world);
    r.place({0, 0, 0}, {300, 0, 0}, {600, 0, 0});
    CHECK(r.host->stewardOf(r.a->playerId()) == kHostPlayer);
    // Nobody but a steward may claim an actor.
    r.a->claimNpc(raider, 0x20749);
    r.pump();
    CHECK_FALSE(r.host->registry().findByForm(raider));

    // A and B walk off together.
    r.place({0, 0, 0}, {80000, 0, 0}, {80500, 0, 0});
    REQUIRE_FALSE(aSaid.empty());
    CHECK(r.a->stewardOf(r.a->playerId()) == r.a->playerId());
    CHECK(r.a->stewardOf(r.b->playerId()) == r.a->playerId());
    CHECK(r.b->stewardOf(r.b->playerId()) == r.a->playerId());
    // B is not the steward: its claim is dropped. A's is taken.
    r.b->claimNpc(raider, 0x20749);
    r.pump();
    CHECK_FALSE(r.host->registry().findByForm(raider));
    r.a->claimNpc(raider, 0x20749);
    r.pump();
    const auto id = r.host->registry().findByForm(raider);
    REQUIRE(id);
    CHECK(r.host->registry().isOwner(*id, r.a->playerId()));
    CHECK(r.a->registry().isOwner(*id, r.a->playerId()));
    CHECK(r.b->registry().isOwner(*id, r.a->playerId()));
    REQUIRE(bSpawns.size() == 1);
    CHECK(bSpawns[0].refForm == raider);
    // A's snapshots reach B through the host.
    ActorState s;
    s.id = *id;
    s.tick = r.tick;
    s.pos = {80100, 5, 0};
    CHECK(r.a->publishMany({s}) == 1);
    r.pump();
    const auto seen = r.b->newestRemote(*id);
    REQUIRE(seen);
    CHECK(seen->pos.x == doctest::Approx(80100));
    // So does what it wears; B's word about A's actor goes nowhere.
    r.a->sendNpcGear(NpcGear{*id, {{0x4822, {}}}});
    r.b->sendNpcGear(NpcGear{*id, {{0x9999, {}}}});
    r.pump();
    REQUIRE(bGear.size() == 1);
    CHECK(bGear[0].items[0].form == 0x4822);
    // B's hit on it goes to A, whose game runs it.
    r.b->sendHit(HitEvent{r.b->avatar(), *id, 0, 0, 0.25f});
    r.pump();
    REQUIRE(aHits.size() == 1);
    CHECK(aHits[0].target == *id);

    // The host gets there: its game has the raider now and takes it over.
    r.place({80200, 0, 0}, {80000, 0, 0}, {80500, 0, 0});
    CHECK(r.host->stewardOf(r.a->playerId()) == kHostPlayer);
    // What A ran was given up for everyone when it stopped being a steward.
    CHECK_FALSE(r.host->registry().find(*id));
    REQUIRE(bGone.size() == 1);
    CHECK(bGone[0] == *id);
    CHECK_FALSE(r.a->registry().find(*id));
    const NetId again = r.host->trackNpc(raider, 0x20749);
    CHECK(r.host->registry().isOwner(again, kHostPlayer));

    // A steward that leaves: its actors are nobody's.
    r.place({0, 0, 0}, {80000, 0, 0}, {80500, 0, 0});
    r.a->claimNpc(0x0001A2B5, 0x20749);
    r.pump();
    const auto second = r.host->registry().findByForm(0x0001A2B5);
    REQUIRE(second);
    r.a->leave();
    r.pump(4);
    CHECK_FALSE(r.host->registry().find(*second));
}
