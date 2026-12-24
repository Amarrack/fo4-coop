#include <doctest/doctest.h>

#include "wp/load_order.h"
#include "wp/session.h"

using namespace wp;

namespace {

LoadOrder order(std::initializer_list<const char*> full, std::initializer_list<const char*> light = {}) {
    LoadOrder lo;
    std::uint16_t i = 0;
    for (const auto* n : full) lo.add(i++, false, n);
    i = 0;
    for (const auto* n : light) lo.add(i++, true, n);
    return lo;
}

const LoadOrder kAllDlc = order({"Fallout4.esm", "DLCRobot.esm", "DLCworkshop01.esm", "DLCCoast.esm", "DLCworkshop02.esm",
                                 "DLCworkshop03.esm", "DLCNukaWorld.esm"});
const LoadOrder kFarHarborOnly = order({"Fallout4.esm", "DLCCoast.esm"});
const LoadOrder kNoDlc = order({"Fallout4.esm"});

std::uint8_t bit(Dlc d) { return static_cast<std::uint8_t>(1u << static_cast<unsigned>(d)); }

struct Pair {
    std::shared_ptr<LoopbackHub> hub = makeLoopbackHub();
    std::unique_ptr<ITransport>  hostNet = makeLoopbackTransport(hub), guestNet = makeLoopbackTransport(hub);
    std::unique_ptr<HostSession>   host;
    std::unique_ptr<ClientSession> guest;
    Tick now = 0;

    Pair(const LoadOrder& hosts, const LoadOrder& guests, DlcRule rule, SessionCallbacks hostCb = {},
         SessionCallbacks guestCb = {}) {
        SessionConfig h;
        h.loadOrder = hosts;
        h.dlcRule = rule;
        host = std::make_unique<HostSession>(*hostNet, h, std::move(hostCb));
        REQUIRE(host->start(27015));
        SessionConfig g;
        g.playerName = "Guest";
        g.loadOrder = guests;
        guest = std::make_unique<ClientSession>(*guestNet, g, std::move(guestCb));
        guest->join("host");
        pump();
    }
    void pump(int ticks = 4) {
        for (int i = 0; i < ticks; ++i) {
            ++now;
            host->update(now);
            guest->update(now);
        }
    }
};

}  // namespace

TEST_CASE("the DLC in a load order are found by file name, whatever the case") {
    CHECK(dlcMask(kAllDlc) == 0x3F);
    CHECK(dlcMask(kNoDlc) == 0);
    CHECK(dlcMask(order({"fallout4.ESM", "dlccoast.esm"})) == bit(Dlc::FarHarbor));
    CHECK(dlcList(bit(Dlc::FarHarbor) | bit(Dlc::NukaWorld)) == "Far Harbor, Nuka-World");
    CHECK(dlcList(0) == "none");
}

TEST_CASE("who may join with other DLC follows the host's rule") {
    const auto fh = bit(Dlc::FarHarbor), nw = bit(Dlc::NukaWorld);
    // The same DLC: always.
    for (auto rule : {DlcRule::Same, DlcRule::HostsDlc, DlcRule::Any}) CHECK(dlcRefusal(fh, fh, rule).empty());
    // The guest lacks one of the host's.
    CHECK(dlcRefusal(fh | nw, fh, DlcRule::Same).find("Nuka-World") != std::string::npos);
    CHECK(!dlcRefusal(fh | nw, fh, DlcRule::HostsDlc).empty());
    CHECK(dlcRefusal(fh | nw, fh, DlcRule::Any).empty());
    // The guest has one more than the host.
    CHECK(dlcRefusal(fh, fh | nw, DlcRule::Same).find("Nuka-World") != std::string::npos);
    CHECK(dlcRefusal(fh, fh | nw, DlcRule::HostsDlc).empty());
    CHECK(dlcRefusal(fh, fh | nw, DlcRule::Any).empty());
    CHECK(dlcWarning(fh, fh).empty());
    CHECK(dlcWarning(fh | nw, fh).find("Nuka-World") != std::string::npos);
}

TEST_CASE("record ids are matched by plugin name") {
    // The host owns only Far Harbor (01); the guest owns everything (Far Harbor is 03).
    const auto toGuest = FormMap::between(kFarHarborOnly, kAllDlc);
    const auto toHost = FormMap::between(kAllDlc, kFarHarborOnly);
    CHECK(!toGuest.identity());
    CHECK(toGuest(0x0001F66Bu) == 0x0001F66Bu);            // Fallout4.esm stays
    CHECK(toGuest(0x01005C7Au) == 0x03005C7Au);            // Far Harbor's marker
    CHECK(toHost(0x03005C7Au) == 0x01005C7Au);
    CHECK(toHost(0x0600B8E6u) == kMissingForm);            // Nuka-World: the host has no such plugin
    CHECK(toHost(0xFF001234u) == 0xFF001234u);             // made while playing
    CHECK(toHost(0u) == 0u);
    CHECK(toHost.missing().size() == 5);
    CHECK(toGuest.missing().empty());
    CHECK(toGuest.renumbered() == 1);
    // The same list: nothing to do.
    CHECK(FormMap::between(kAllDlc, kAllDlc).identity());
    // A list that is not known changes nothing.
    CHECK(FormMap::between(LoadOrder{}, kAllDlc)(0x06001234u) == 0x06001234u);
}

TEST_CASE("light plugins (Creation Club) are matched by name too") {
    const auto a = order({"Fallout4.esm", "ccA.esm"}, {"ccPip.esl", "ccArmor.esl"});
    const auto b = order({"Fallout4.esm", "HD.esm", "ccA.esm"}, {"ccArmor.esl", "ccOther.esl", "ccPip.esl"});
    const auto ab = FormMap::between(a, b);
    CHECK(ab(0x01000ABCu) == 0x02000ABCu);
    CHECK(ab(0xFE000801u) == 0xFE002801u);   // ccPip: light 000 -> 002
    CHECK(ab(0xFE001801u) == 0xFE000801u);   // ccArmor: light 001 -> 000
    const auto ba = FormMap::between(b, a);
    CHECK(ba(0xFE001801u) == kMissingForm);  // ccOther is not in a
    CHECK(ba(0x01000001u) == kMissingForm);  // HD.esm neither
    CHECK(ba(0xFE002801u) == 0xFE000801u);
}

TEST_CASE("a message's ids are mapped, lists lose what the other game lacks, single things are dropped") {
    const auto toHost = FormMap::between(kAllDlc, kFarHarborOnly);
    Message spawn = NpcSpawn{5, 0xFF000111u, 0x03001234u};
    CHECK(mapForms(spawn, toHost));
    CHECK(std::get<NpcSpawn>(spawn).refForm == 0xFF000111u);
    CHECK(std::get<NpcSpawn>(spawn).baseForm == 0x01001234u);

    Message robot = NpcSpawn{6, 0xFF000112u, 0x01000FF0u};   // an Automatron robot
    CHECK(!mapForms(robot, toHost));

    Equipment gear;
    gear.items.push_back({0x0001F66Bu, {0x0004F21Du}});
    gear.items.push_back({0x06001111u, {}});                 // a Nuka-World gun
    gear.items.push_back({0x03002222u, {0x06003333u}});      // a Far Harbor gun with a Nuka-World part
    Message m = gear;
    CHECK(mapForms(m, toHost));
    const auto& items = std::get<Equipment>(m).items;
    REQUIRE(items.size() == 2);
    CHECK(items[0].form == 0x0001F66Bu);
    CHECK(items[1].form == 0x01002222u);
    CHECK(items[1].mods.empty());

    Message area = PlayerArea{1, 0x0600290Fu};               // outdoors in Nuka-World
    CHECK(mapForms(area, toHost));
    CHECK(std::get<PlayerArea>(area).area == kMissingForm);

    Message scene = StoryEvent{1, StoryKind::Scene, 0x03000010u, 3, 1.f};
    CHECK(mapForms(scene, toHost));
    CHECK(std::get<StoryEvent>(scene).a == 0x01000010u);
    CHECK(std::get<StoryEvent>(scene).b == 3);               // a phase, not an id
}

TEST_CASE("the Welcome carries the host's DLC, rule and load order") {
    Welcome w;
    w.yourId = 1;
    w.dlc = 0x24;
    w.dlcRule = 1;
    w.plugins = {{0, false, "Fallout4.esm"}, {3, false, "DLCCoast.esm"}, {0x123, true, "ccThing.esl"}};
    const auto back = decode(encode(w));
    REQUIRE(back);
    const auto& r = std::get<Welcome>(*back);
    CHECK(r.dlc == 0x24);
    CHECK(r.dlcRule == 1);
    CHECK(r.plugins == w.plugins);
    Hello h;
    h.dlc = 0x3F;
    CHECK(std::get<Hello>(*decode(encode(h))).dlc == 0x3F);
}

TEST_CASE("a guest without the host's DLC is turned away and told which") {
    Reject got;
    SessionCallbacks cb;
    cb.onRejected = [&](const Reject& r) { got = r; };
    Pair p(kAllDlc, kFarHarborOnly, DlcRule::Same, {}, cb);
    CHECK(p.guest->state() == ClientSession::State::Rejected);
    CHECK((got.reason == RejectReason::DlcMismatch));
    CHECK(got.detail.find("Nuka-World") != std::string::npos);
    CHECK(got.detail.find("Automatron") != std::string::npos);
}

TEST_CASE("a guest with more DLC than the host joins under dlc_rule 1 and speaks the host's ids") {
    std::vector<Collected> hostHeard, guestHeard;
    std::vector<PlayerArea> hostAreas;
    SessionCallbacks hostCb, guestCb;
    hostCb.onCollected = [&](const Collected& c) { hostHeard.push_back(c); };
    hostCb.onArea = [&](const PlayerArea& a) { hostAreas.push_back(a); };
    guestCb.onCollected = [&](const Collected& c) { guestHeard.push_back(c); };
    Pair p(kFarHarborOnly, kAllDlc, DlcRule::HostsDlc, hostCb, guestCb);
    REQUIRE(p.guest->state() == ClientSession::State::InSession);
    CHECK(p.guest->hostDlc() == bit(Dlc::FarHarbor));

    // The guest picks up a Far Harbor magazine (03 in its game): the host hears 01.
    p.guest->sendCollected(0x03004F12u);
    // A Nuka-World magazine is nothing the host's game has: not sent.
    p.guest->sendCollected(0x06004F13u);
    // The guest stands outdoors in Far Harbor.
    p.guest->setArea(0x03000B0Fu);
    p.pump();
    REQUIRE(hostHeard.size() == 1);
    CHECK(hostHeard[0].item == 0x01004F12u);
    CHECK(p.guest->formsLostOut() == 1);
    REQUIRE(!hostAreas.empty());
    CHECK(hostAreas.back().area == 0x01000B0Fu);

    // And back: what the host collects arrives in the guest's numbering.
    p.host->sendCollected(0x01004F99u);
    p.pump();
    REQUIRE(guestHeard.size() == 1);
    CHECK(guestHeard[0].item == 0x03004F99u);
}

TEST_CASE("under dlc_rule 0 a guest with more DLC than the host is turned away too") {
    Pair p(kFarHarborOnly, kAllDlc, DlcRule::Same);
    CHECK(p.guest->state() == ClientSession::State::Rejected);
}
