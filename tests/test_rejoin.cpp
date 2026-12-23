// Coming back into a session (a dropped guest, a restarted game) and sessions that go on
// when their host leaves or vanishes.
#include <doctest/doctest.h>

#include <algorithm>
#include <memory>
#include <optional>

#include "wp/session.h"

using namespace wp;

namespace {

SessionConfig cfg(const std::string& name) {
    SessionConfig c;
    c.playerName = name;
    c.loadOrderHash = 7;
    c.listenPort = 27015;
    return c;
}

// What one game was told, for checking.
struct Heard {
    std::vector<ContainerChange> boxes;
    std::vector<Collected>       collected;
    std::vector<QuestProgress>   quests;
    std::vector<QuestReward>     rewards;
    std::vector<PlayerId>        joined, left;
    std::vector<NetId>           npcGone;
    std::vector<std::pair<bool, bool>> link;
    std::vector<PlayerId>        caughtUp;
    SessionCallbacks cb() {
        SessionCallbacks c;
        c.onContainer = [this](const ContainerChange& x) { boxes.push_back(x); };
        c.onCollected = [this](const Collected& x) { collected.push_back(x); };
        c.onQuest = [this](const QuestProgress& x) { quests.push_back(x); };
        c.onQuestReward = [this](const QuestReward& x) { rewards.push_back(x); };
        c.onPlayerJoined = [this](const PlayerInfo& p, NetId) { joined.push_back(p.id); };
        c.onPlayerLeft = [this](PlayerId id) { left.push_back(id); };
        c.onNpcGone = [this](NetId id) { npcGone.push_back(id); };
        c.onLink = [this](bool lost, bool moved) { link.emplace_back(lost, moved); };
        c.onCatchUp = [this](PlayerId id) { caughtUp.push_back(id); };
        return c;
    }
    void clear() { *this = Heard{}; }
};

struct Guest {
    std::unique_ptr<ITransport>    net;
    std::unique_ptr<ClientSession> session;
    Heard                          heard;
};

struct World {
    std::shared_ptr<LoopbackHub>  hub = makeLoopbackHub();
    std::unique_ptr<ITransport>   hostNet = makeLoopbackTransport(hub);
    Heard                         hostHeard;
    std::unique_ptr<HostSession>  host;
    std::vector<std::unique_ptr<Guest>> guests;
    Tick now = 0;

    explicit World(SessionConfig hostCfg = cfg("Host")) {
        host = std::make_unique<HostSession>(*hostNet, std::move(hostCfg), hostHeard.cb());
        REQUIRE(host->start(27015));
    }

    Guest& addGuest(SessionConfig c) {
        guests.push_back(std::make_unique<Guest>());
        auto& g = *guests.back();
        g.net = makeLoopbackTransport(hub);
        g.session = std::make_unique<ClientSession>(*g.net, std::move(c), g.heard.cb());
        g.session->join("host");
        pump();
        return g;
    }
    Guest& addGuest(const std::string& name) { return addGuest(cfg(name)); }

    void pump(int ticks = 3) {
        for (int i = 0; i < ticks; ++i) {
            ++now;
            if (host) host->update(now);
            for (auto& g : guests)
                if (g->session) g->session->update(now);
        }
    }
};

using S = ClientSession::State;

}  // namespace

TEST_CASE("Hello, Welcome and the handover messages round-trip") {
    Hello h;
    h.name = "Nate";
    h.session = 0x1122334455667788ull;
    h.key = 0x99AABBCCDDEEFF00ull;
    h.was = 2;
    h.resume = true;
    h.listenPort = 27016;
    auto m = decode(encode(h));
    REQUIRE(m);
    const auto& dh = std::get<Hello>(*m);
    CHECK(dh.session == h.session);
    CHECK(dh.key == h.key);
    CHECK(dh.was == 2);
    CHECK(dh.resume);
    CHECK(dh.listenPort == 27016);

    Welcome w;
    w.yourId = 2;
    w.hostId = 1;
    w.session = 5;
    w.key = 6;
    w.resumed = true;
    m = decode(encode(w));
    REQUIRE(m);
    const auto& dw = std::get<Welcome>(*m);
    CHECK(dw.hostId == 1);
    CHECK(dw.session == 5);
    CHECK(dw.key == 6);
    CHECK(dw.resumed);

    const Succession s{2, "steam:76561198000000001"};
    m = decode(encode(s));
    REQUIRE(m);
    CHECK(std::get<Succession>(*m) == s);
    const HostHandover bye{1, "203.0.113.5:27015"};
    m = decode(encode(bye));
    REQUIRE(m);
    CHECK(std::get<HostHandover>(*m) == bye);
    HandoverState part{7, 1, 3, {1, 2, 3, 250}};
    m = decode(encode(part));
    REQUIRE(m);
    CHECK(std::get<HandoverState>(*m) == part);
    part.part = 3;  // past the end
    CHECK_FALSE(decode(encode(part)));
    CHECK(isReliable(Message{s}));
    CHECK(isReliable(Message{part}));
    CHECK(isReliable(Message{bye}));
}

TEST_CASE("a frozen host: guests notice the silence, keep trying, and are back in their seats when it runs again") {
    World w;
    auto& a = w.addGuest("A");
    auto& b = w.addGuest("B");
    w.host->trackNpc(0x1234, 0x20);
    w.host->sendContainer(0x1000, 0xF, -3);
    CHECK(w.host->sendCollected(0x2000));
    CHECK(w.host->sendQuest(0x3000, QuestChange::Stage, 10));
    Appearance look;
    look.race = 0x13746;
    a.session->publishAppearance(look);
    a.session->setArea(0x3C);
    a.session->setLife(true);
    w.pump();
    const NetId aAvatarBefore = a.session->avatar();
    REQUIRE(w.host->appearanceOf(aAvatarBefore));
    a.heard.clear();
    b.heard.clear();
    w.hostHeard.clear();

    // The host's game hangs for 12 s: nothing comes from it.
    for (int i = 0; i < kTickRate * 12; ++i) {
        ++w.now;
        a.session->update(w.now);
        b.session->update(w.now);
    }
    CHECK(a.session->state() == S::Reconnecting);
    CHECK(b.session->state() == S::Reconnecting);
    // The host's actors went back to the guest's own game, the others' stand-ins are gone.
    CHECK(a.heard.npcGone.size() == 1);
    CHECK(std::count(a.heard.left.begin(), a.heard.left.end(), PlayerId{0}) == 1);
    CHECK(std::count(a.heard.left.begin(), a.heard.left.end(), PlayerId{2}) == 1);
    REQUIRE(a.heard.link.size() == 1);
    CHECK(a.heard.link[0].first);
    CHECK(a.session->remoteAvatars().empty());

    // It runs again. It finds both guests silent and drops them; they are trying already.
    // Meanwhile the host's own game did things.
    w.pump(1);
    w.host->sendContainer(0x1000, 0xF, -2);
    w.host->sendContainer(0x1111, 0xA, 5);
    CHECK(w.host->sendCollected(0x2001));
    CHECK(w.host->sendQuest(0x3000, QuestChange::Stage, 20));
    w.host->sendQuestReward(0xF, 100, 0x3000);
    w.pump(kTickRate * 5);

    CHECK(a.session->state() == S::InSession);
    CHECK(b.session->state() == S::InSession);
    CHECK(a.session->playerId() == 1);
    CHECK(b.session->playerId() == 2);
    CHECK(a.session->welcomes() == 2);
    CHECK(w.host->away().empty());
    CHECK(w.host->players().size() == 3);
    REQUIRE(a.heard.link.size() == 2);
    CHECK_FALSE(a.heard.link[1].first);
    CHECK_FALSE(a.heard.link[1].second);  // the same host

    // Only what happened while away: not the -3 from before, which A's game already has.
    std::int32_t box1000 = 0, box1111 = 0;
    for (const auto& c : a.heard.boxes) {
        if (c.container == 0x1000) box1000 += c.count;
        if (c.container == 0x1111) box1111 += c.count;
    }
    CHECK(box1000 == -2);
    CHECK(box1111 == 5);
    REQUIRE(a.heard.collected.size() == 1);
    CHECK(a.heard.collected[0].item == 0x2001);
    REQUIRE(a.heard.quests.size() == 1);
    CHECK(a.heard.quests[0].value == 20);
    REQUIRE(a.heard.rewards.size() == 1);
    CHECK(a.heard.rewards[0].count == 100);
    // The host's game is asked to tell the containers around the players again.
    CHECK(std::count(w.hostHeard.caughtUp.begin(), w.hostHeard.caughtUp.end(), PlayerId{1}) == 1);
    // A's own character: its look, where it is and that it is down are known again.
    REQUIRE(w.host->appearanceOf(a.session->avatar()));
    CHECK(w.host->appearanceOf(a.session->avatar())->race == 0x13746);
    CHECK(w.host->isDown(1));
    // Everyone sees everyone again, and the host's actor is announced again.
    CHECK(a.session->players().size() == 3);
    CHECK(b.session->players().size() == 3);
    CHECK(a.session->remoteAvatars().size() == 2);
    CHECK(a.session->registry().findByForm(0x1234));
}

TEST_CASE("a guest that never gets back in gives up after the time it was given") {
    World w;
    auto c = cfg("A");
    c.rejoinFor = kTickRate * 20;
    c.handover = false;  // or it would host the session itself after a while
    auto& a = w.addGuest(c);
    REQUIRE(a.session->state() == S::InSession);
    w.host.reset();
    w.hostNet.reset();
    w.pump(2);
    CHECK(a.session->state() == S::Reconnecting);
    w.pump(kTickRate * 21);
    CHECK(a.session->state() == S::Disconnected);
    CHECK_FALSE(a.session->failure().empty());
}

TEST_CASE("with rejoining switched off a lost connection ends the session as before") {
    World w;
    auto c = cfg("A");
    c.rejoinFor = 0;
    auto& a = w.addGuest(c);
    w.host.reset();
    w.hostNet.reset();
    w.pump(2);
    CHECK(a.session->state() == S::Disconnected);
}

TEST_CASE("a guest whose game was started again gets its old seat from the ticket and is told everything") {
    World w;
    auto& a = w.addGuest("A");
    auto& b = w.addGuest("B");
    const auto ticket = b.session->ticket();
    REQUIRE(ticket.id == 2);
    w.host->sendContainer(0x1000, 0xF, -3);
    CHECK(w.host->sendCollected(0x2000));
    w.pump();

    // B's game crashes.
    b.session.reset();
    b.net.reset();
    w.pump();
    CHECK(w.host->players().size() == 2);
    REQUIRE(w.host->away().size() == 1);
    CHECK(w.host->away()[0].name == "B");
    w.host->sendContainer(0x1000, 0xF, -1);

    // Someone new joins meanwhile: B's seat is kept, the newcomer gets the free one.
    auto& d = w.addGuest("D");
    CHECK(d.session->playerId() == 3);

    // B starts the game again and joins with the ticket its plugin kept on disk.
    auto c = cfg("B");
    c.rejoinSession = ticket.session;
    c.rejoinKey = ticket.key;
    c.rejoinWas = ticket.id;
    auto& b2 = w.addGuest(c);
    CHECK(b2.session->state() == S::InSession);
    CHECK(b2.session->playerId() == 2);
    CHECK(b2.session->ticket() == ticket);
    // Its game is fresh from a save: everything from the start of the session.
    std::int32_t sum = 0;
    for (const auto& x : b2.heard.boxes) sum += x.count;
    CHECK(sum == -4);
    CHECK(b2.heard.collected.size() == 1);
    CHECK(w.host->away().empty());
    (void)a;
}

TEST_CASE("a full session: the seat of whoever has been gone longest goes to a new player") {
    World w;
    auto& a = w.addGuest("A");
    auto& b = w.addGuest("B");
    auto& c = w.addGuest("C");
    const auto aTicket = a.session->ticket();
    a.session.reset();
    a.net.reset();
    w.pump(10);
    b.session.reset();
    b.net.reset();
    w.pump(10);
    CHECK(w.host->away().size() == 2);
    auto& d = w.addGuest("D");
    CHECK(d.session->state() == S::InSession);
    CHECK(d.session->playerId() == 1);  // A's seat: A left first
    // A comes back too late: its key opens nothing, it is a new player in B's old seat.
    auto ca = cfg("A");
    ca.rejoinSession = aTicket.session;
    ca.rejoinKey = aTicket.key;
    ca.rejoinWas = aTicket.id;
    auto& a2 = w.addGuest(ca);
    CHECK(a2.session->state() == S::InSession);
    CHECK(a2.session->playerId() == 2);
    // And now it is full for real.
    auto& e = w.addGuest("E");
    CHECK(e.session->state() == S::Rejected);
    (void)c;
}

TEST_CASE("the host names the guest who would take over and keeps a copy of its records with that guest") {
    World w;
    CHECK(w.host->heir() == kNoPlayer);
    auto& a = w.addGuest("A");
    auto& b = w.addGuest("B");
    CHECK(w.host->heir() == 1);
    CHECK(a.session->heir() == 1);
    CHECK(b.session->heir() == 1);
    // A leaves: B is next.
    a.session->leave();
    w.pump();
    CHECK(w.host->heir() == 2);
    CHECK(b.session->heir() == 2);
    b.session->leave();
    w.pump();
    CHECK(w.host->heir() == kNoPlayer);
}

TEST_CASE("the host leaves: the session goes on with a guest as host, nobody is renumbered, nothing kept is lost") {
    auto hc = cfg("Host");
    hc.difficulty = kDifficultySurvival;
    World w(hc);
    auto& a = w.addGuest("A");
    auto& b = w.addGuest("B");
    const auto session = w.host->sessionId();
    const auto hostTicket = w.host->ticket();
    w.host->sendContainer(0x1000, 0xF, -3);
    b.session->sendContainer(0x1001, 0xA, 2);
    CHECK(w.host->sendCollected(0x2000));
    CHECK(w.host->sendQuest(0x3000, QuestChange::Stage, 10));
    w.host->sendOpenState(0x4000, true);
    w.host->sendOpenState(0xFF000123, true);  // an id of the old host's own game: means nothing later
    w.host->sendLockState(0x5000, false);
    w.host->sendDestruction(0x6000, 2);
    Appearance look;
    look.race = 0x13746;
    a.session->publishAppearance(look);
    a.session->setArea(0x3C);
    w.pump();
    a.heard.clear();
    b.heard.clear();

    // The host quits.
    CHECK(w.host->handOver() == 1);
    w.pump(2);
    w.host.reset();
    w.hostNet.reset();
    w.pump(2);
    REQUIRE(a.session->state() == S::TakingOver);
    CHECK(b.session->state() == S::Reconnecting);
    CHECK(b.heard.link == std::vector<std::pair<bool, bool>>{{true, false}});

    // A's game starts hosting from what the old host handed it.
    const Takeover t = a.session->takeover();
    CHECK(t.goodbye);
    CHECK(t.self == 1);
    CHECK(t.session == session);
    CHECK(t.difficulty == kDifficultySurvival);
    CHECK_FALSE(t.state.empty());
    a.session.reset();
    a.net = makeLoopbackTransport(w.hub);
    Heard newHostHeard;
    auto ac = cfg("A");
    HostSession newHost(*a.net, ac, newHostHeard.cb());
    newHost.adopt(t);
    REQUIRE(newHost.start(27015));
    CHECK(newHost.self() == 1);
    CHECK(newHost.sessionId() == session);
    REQUIRE(newHost.appearanceOf(newHost.avatar()));
    CHECK(newHost.appearanceOf(newHost.avatar())->race == 0x13746);
    // The old host and B have their seats kept.
    CHECK(newHost.away().size() == 2);

    auto pump = [&](int ticks) {
        for (int i = 0; i < ticks; ++i) {
            ++w.now;
            newHost.update(w.now);
            for (auto& g : w.guests)
                if (g->session) g->session->update(w.now);
        }
    };
    pump(kTickRate * 5);

    // B found the new host by itself and is who it was; its game ran on, so nothing is told twice.
    REQUIRE(b.session->state() == S::InSession);
    CHECK(b.session->playerId() == 2);
    CHECK(b.session->hostId() == 1);
    CHECK(b.session->hostDifficulty() == kDifficultySurvival);
    CHECK(b.heard.boxes.empty());
    CHECK(b.heard.collected.empty());
    CHECK(b.heard.quests.empty());
    REQUIRE(b.heard.link.size() == 2);
    CHECK(b.heard.link[1] == std::pair<bool, bool>{false, true});
    CHECK(b.session->players().size() == 2);
    CHECK(newHost.heir() == 2);  // and B would be next

    // The session works with the new host: B's change reaches it, its own reaches B.
    b.session->sendContainer(0x1002, 0xB, 1);
    newHost.sendContainer(0x1003, 0xC, 1);
    pump(3);
    REQUIRE(newHostHeard.boxes.size() == 1);
    CHECK(newHostHeard.boxes[0].player == 2);
    REQUIRE(b.heard.boxes.size() == 1);
    CHECK(b.heard.boxes[0].player == 1);

    // Someone who joins now is told what the OLD host kept, and what happened since.
    w.guests.push_back(std::make_unique<Guest>());
    auto& d = *w.guests.back();
    d.net = makeLoopbackTransport(w.hub);
    d.session = std::make_unique<ClientSession>(*d.net, cfg("D"), d.heard.cb());
    d.session->join("host");
    pump(3);
    REQUIRE(d.session->state() == S::InSession);
    CHECK(d.session->playerId() == 3);  // 0 is kept for the old host, 2 is B
    CHECK(d.session->hostId() == 1);
    std::int32_t sum = 0;
    for (const auto& x : d.heard.boxes) sum += x.count;
    CHECK(sum == -3 + 2 + 1 + 1);
    REQUIRE(d.heard.collected.size() == 1);
    CHECK(d.heard.collected[0].item == 0x2000);
    REQUIRE(d.heard.quests.size() == 1);
    CHECK(d.heard.quests[0].late);

    // The old host starts its game again and joins as a guest with its own ticket: player 0 again.
    auto oc = cfg("Host");
    oc.rejoinSession = hostTicket.session;
    oc.rejoinKey = hostTicket.key;
    oc.rejoinWas = hostTicket.id;
    w.guests.push_back(std::make_unique<Guest>());
    auto& old = *w.guests.back();
    old.net = makeLoopbackTransport(w.hub);
    old.session = std::make_unique<ClientSession>(*old.net, oc, old.heard.cb());
    old.session->join("host");
    pump(3);
    REQUIRE(old.session->state() == S::InSession);
    CHECK(old.session->playerId() == 0);
    CHECK(old.session->hostId() == 1);
    CHECK(newHost.away().empty());
    CHECK(newHost.players().size() == 4);
}

TEST_CASE("the host vanishes: after a wait its heir takes over and the others find it") {
    auto hc = cfg("Host");
    hc.backupEvery = kTickRate;
    World w(hc);
    auto ca = cfg("A");
    ca.takeoverAfter = kTickRate * 6;
    auto cb = cfg("B");
    cb.takeoverAfter = kTickRate * 6;
    auto& a = w.addGuest(ca);
    auto& b = w.addGuest(cb);
    CHECK(w.host->sendQuest(0x3000, QuestChange::Stage, 10));
    w.pump(kTickRate + 2);  // long enough for the heir's copy to be renewed
    // The host's PC loses power: no goodbye.
    w.host.reset();
    w.hostNet.reset();
    w.pump(2);
    CHECK(a.session->state() == S::Reconnecting);
    CHECK(b.session->state() == S::Reconnecting);
    // For a while both only try the old host.
    w.pump(kTickRate * 5);
    CHECK(a.session->state() == S::Reconnecting);
    w.pump(kTickRate * 2);
    REQUIRE(a.session->state() == S::TakingOver);
    CHECK(b.session->state() == S::Reconnecting);

    const Takeover t = a.session->takeover();
    CHECK_FALSE(t.goodbye);
    a.session.reset();
    a.net = makeLoopbackTransport(w.hub);
    HostSession newHost(*a.net, cfg("A"));
    newHost.adopt(t);
    REQUIRE(newHost.start(27015));
    for (int i = 0; i < kTickRate * 12; ++i) {
        ++w.now;
        newHost.update(w.now);
        b.session->update(w.now);
    }
    REQUIRE(b.session->state() == S::InSession);
    CHECK(b.session->playerId() == 2);
    CHECK(b.session->hostId() == 1);
    CHECK(newHost.quests().size() == 1);
}

TEST_CASE("taking over without any copy of the old host's records still keeps everyone's player id") {
    World w;
    auto& a = w.addGuest("A");
    auto& b = w.addGuest("B");
    Takeover t = [&] {
        w.host->handOver();
        w.pump(2);
        w.host.reset();
        w.hostNet.reset();
        w.pump(2);
        REQUIRE(a.session->state() == S::TakingOver);
        return a.session->takeover();
    }();
    t.state.clear();  // as if no copy had arrived yet
    a.session.reset();
    a.net = makeLoopbackTransport(w.hub);
    HostSession newHost(*a.net, cfg("A"));
    newHost.adopt(t);
    REQUIRE(newHost.start(27015));
    for (int i = 0; i < kTickRate * 5; ++i) {
        ++w.now;
        newHost.update(w.now);
        b.session->update(w.now);
    }
    REQUIRE(b.session->state() == S::InSession);
    CHECK(b.session->playerId() == 2);
}

TEST_CASE("a copy of the host's records that is cut short or garbled is refused whole") {
    World w;
    auto& a = w.addGuest("A");
    w.host->sendContainer(0x1000, 0xF, -3);
    CHECK(w.host->sendQuest(0x3000, QuestChange::Stage, 10));
    w.pump();
    auto bytes = w.host->exportState();
    Takeover t;
    t.session = w.host->sessionId();
    t.self = 1;
    for (std::size_t cut : {std::size_t{0}, std::size_t{3}, bytes.size() / 2, bytes.size() - 1}) {
        auto net = makeLoopbackTransport(makeLoopbackHub());
        HostSession h(*net, cfg("A"));
        t.state.assign(bytes.begin(), bytes.begin() + static_cast<std::ptrdiff_t>(cut));
        h.adopt(t);
        CHECK(h.quests().empty());
    }
    auto net = makeLoopbackTransport(makeLoopbackHub());
    HostSession h(*net, cfg("A"));
    t.state = bytes;
    h.adopt(t);
    CHECK(h.quests().size() == 1);
    (void)a;
}

TEST_CASE("a host that leaves with nobody to take over, or with handover switched off, ends the session") {
    {
        auto hc = cfg("Host");
        hc.handover = false;
        World w(hc);
        auto& a = w.addGuest("A");
        CHECK(w.host->heir() == kNoPlayer);
        CHECK(w.host->handOver() == kNoPlayer);
        w.pump(3);
        CHECK(a.session->state() == S::Disconnected);
    }
    {
        World w;
        auto c = cfg("A");
        c.handover = false;  // this guest does not want to host
        auto& a = w.addGuest(c);
        w.host->handOver();
        w.pump(3);
        CHECK(a.session->state() == S::Disconnected);
    }
}

TEST_CASE("a second Hello over a connection the host still holds is the same player coming back") {
    World w;
    auto& b = w.addGuest("B");
    w.host->sendContainer(0x1000, 0xF, -3);
    w.pump();
    // A game talking to the host over one link that never closes on the host's side.
    auto raw = makeLoopbackTransport(w.hub);
    const ConnId conn = raw->connect("host");
    auto hear = [&](std::optional<Welcome>& welcome) {
        TransportEvent ev;
        while (raw->poll(ev)) {
            if (ev.type != TransportEvent::Type::Data) continue;
            if (auto m = decode(ev.data))
                if (auto* x = std::get_if<Welcome>(&*m)) welcome = *x;
        }
    };
    Hello h;
    h.gameVersion = SessionConfig{}.gameVersion;
    h.modVersion = SessionConfig{}.modVersion;
    h.loadOrderHash = 7;
    h.name = "C";
    raw->send(conn, encode(h), Channel::Reliable);
    w.pump();
    std::optional<Welcome> first, second;
    hear(first);
    REQUIRE(first);
    CHECK(first->yourId == 2);
    CHECK_FALSE(first->resumed);
    b.heard.clear();

    h.session = first->session;
    h.key = first->key;
    h.was = first->yourId;
    h.resume = true;
    raw->send(conn, encode(h), Channel::Reliable);
    w.pump();
    hear(second);
    REQUIRE(second);
    CHECK(second->yourId == 2);
    CHECK(second->resumed);
    CHECK(second->yourAvatar != first->yourAvatar);
    CHECK(w.host->players().size() == 3);
    // The other guest saw it go and come back.
    CHECK(b.heard.left == std::vector<PlayerId>{2});
    CHECK(b.heard.joined == std::vector<PlayerId>{2});
}
