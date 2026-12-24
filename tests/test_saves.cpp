#include <doctest/doctest.h>

#include <algorithm>

#include "wp/save_book.h"
#include "wp/session.h"

using namespace wp;
using namespace wp::saves;

namespace {
SessionConfig cfg(const std::string& name) {
    SessionConfig c;
    c.playerName = name;
    c.loadOrderHash = 7;
    return c;
}
}  // namespace

TEST_CASE("saves: the book keeps where each save belongs, through its file and back") {
    SaveBook book;
    book.note({"Save12_ABCD_Nick_Commonwealth", {0x1111, 0, ""}, Role::Host, 100});
    book.note({"Quicksave0_ABCD_Nick", {0, 0x2222, "Zed\tthe\nhost"}, Role::Guest, 200});
    book.note({"Save3_solo", {}, Role::Solo, 50});
    CHECK(book.size() == 3);

    // The game names saves with or without folder and ending, in any case.
    const auto* q = book.find("C:\\Users\\x\\Saves\\QUICKSAVE0_abcd_nick.fos");
    REQUIRE(q);
    CHECK(q->lineage.joined == 0x2222);
    CHECK(q->during == Role::Guest);
    CHECK(book.find("Save99") == nullptr);

    SaveBook back;
    back.parse(book.text());
    REQUIRE(back.size() == 3);
    CHECK(back.find("save12_abcd_nick_commonwealth")->lineage.own == 0x1111);
    CHECK(back.find("Quicksave0_ABCD_Nick")->lineage.hostName == "Zed the host");  // one line each, whatever the name
    CHECK(back.find("Save3_solo")->when == 50);

    // The same save written again replaces its note; a deleted one is forgotten.
    back.note({"save3_SOLO.fos", {0x1111, 0, ""}, Role::Host, 300});
    CHECK(back.size() == 3);
    CHECK(back.find("Save3_solo")->lineage.own == 0x1111);
    back.erase("Save12_ABCD_Nick_Commonwealth.fos");
    CHECK(back.size() == 2);

    // Rubbish in the file costs only its own line.
    SaveBook odd;
    odd.parse("hello\n1\t\t0\t0\t0\t0\t\n1\tGood\t0\tff\t2\t77\tZed\r\n9\tOther\t0\t0\t0\t0\t\n1\tBad\tzz\t0\t0\t0\t\n1\tRole\t0\t0\t7\t0\t\n");
    REQUIRE(odd.size() == 1);
    CHECK(odd.find("good")->lineage.joined == 0xff);
    CHECK(odd.find("good")->lineage.hostName == "Zed");
}

TEST_CASE("saves: the newest save of a campaign is found, and the book forgets its oldest notes") {
    SaveBook book;
    book.note({"B", {0, 0x5, "Zed"}, Role::Guest, 300});
    book.note({"A", {0, 0x5, "Zed"}, Role::Guest, 100});   // noted later, but older
    book.note({"C", {0, 0x6, "Amy"}, Role::Guest, 400});
    book.note({"H", {0x5, 0, ""}, Role::Host, 500});
    REQUIRE(book.newestOf(0x5));
    CHECK(book.newestOf(0x5)->name == "B");
    CHECK(book.newestOf(0x5, true)->name == "H");
    CHECK(book.newestOf(0x7) == nullptr);
    CHECK(book.newestOf(0) == nullptr);

    for (int i = 0; i < 500; ++i) book.note({"S" + std::to_string(i), {}, Role::Solo, 1000 + i});
    CHECK(book.size() == SaveBook::kMaxNotes);
    CHECK(book.find("A") == nullptr);
    CHECK(book.find("S499") != nullptr);
}

TEST_CASE("saves: what joining a host means for the loaded save") {
    CHECK(judgeJoin({}, 0x9) == JoinVerdict::FirstTime);
    CHECK(judgeJoin({0, 0x9, "Zed"}, 0x9) == JoinVerdict::Continuing);
    CHECK(judgeJoin({0x4, 0x9, "Zed"}, 0x9) == JoinVerdict::Continuing);
    CHECK(judgeJoin({0, 0x8, "Amy"}, 0x9) == JoinVerdict::OtherCampaign);
    CHECK(judgeJoin({0x4, 0, ""}, 0x9) == JoinVerdict::OwnCampaign);
    CHECK(judgeJoin({}, 0) == JoinVerdict::FirstTime);  // a host that told no campaign
}

TEST_CASE("saves: names of the plugin's own saves and of the game's rotating ones") {
    CHECK(coopSaveName("Nick F.", "Zed-99", 0xABCD1234, 0) == "Coop_NickF_Zed99_1234_1");
    CHECK(coopSaveName("Nick F.", "Zed-99", 0xABCD1234, 1) == "Coop_NickF_Zed99_1234_2");
    CHECK(coopSaveName("Nick F.", "Zed-99", 0xABCD1234, 2) == "Coop_NickF_Zed99_1234_1");
    CHECK(coopSaveName("", "\xE2\x98\x83", 0, 0) == "Coop_Host_Player_0000_1");  // nothing usable in the names
    CHECK(coopSaveName("AVeryLongSteamNameIndeed", "x", 1, 0) == "Coop_AVeryLongSte_x_0001_1");
    CHECK(isCoopSave("coop_nickf_zed99_1234_2.fos"));
    CHECK(!isCoopSave("Save1_Coop.fos"));

    CHECK(isRotatingSave("Quicksave0_1A2B3C4D_0_4E69636B_Commonwealth_000102_20261220_12_2.fos"));
    CHECK(isRotatingSave("AUTOSAVE3_1A2B.FOS"));
    CHECK(isRotatingSave("Exitsave0_1A2B.f4se"));
    CHECK(!isRotatingSave("Save12_1A2B.fos"));
    CHECK(!isRotatingSave("Coop_NickF_Zed99_1234_1.fos"));
    CHECK(!isRotatingSave("Quicksave0_1A2B.fos.bak"));

    CHECK(newCampaignId(0, 0) != 0);
    CHECK(newCampaignId(1, 2) != newCampaignId(2, 1));
    CHECK(newCampaignId(1700000000, 1) != newCampaignId(1700000000, 2));
}

TEST_CASE("saves: copies of the rotating saves are made only when something changed, and old sets go") {
    const std::vector<FileInfo> now{{"Quicksave0_A.fos", 100, 5}, {"Autosave1_A.fos", 200, 6}};
    CHECK(sameFiles(now, {{"autosave1_a.fos", 200, 6}, {"quicksave0_a.fos", 100, 5}}));
    CHECK(!sameFiles(now, {{"autosave1_a.fos", 200, 7}, {"quicksave0_a.fos", 100, 5}}));
    CHECK(!sameFiles(now, {{"quicksave0_a.fos", 100, 5}}));
    CHECK(sameFiles({}, {}));

    const std::vector<std::string> sets{"before-20261223-183400", "before-20261220-090000", "before-20261222-120000",
                                        "before-20261221-070000"};
    CHECK(setsToRemove(sets, 3) == std::vector<std::string>{"before-20261220-090000"});
    CHECK(setsToRemove(sets, 4).empty());
    CHECK(setsToRemove(sets, 9).empty());
    CHECK(setsToRemove(sets, 0).size() == 4);
}

TEST_CASE("saves: the host tells every guest which co-op game this is and when it saved, also who joins later") {
    std::vector<CampaignMark> aHeard, bHeard, hostHeard;
    auto hub = makeLoopbackHub();
    auto hostNet = makeLoopbackTransport(hub);
    SessionCallbacks hostCb, aCb, bCb;
    hostCb.onCampaign = [&](const CampaignMark& m) { hostHeard.push_back(m); };
    aCb.onCampaign = [&](const CampaignMark& m) { aHeard.push_back(m); };
    bCb.onCampaign = [&](const CampaignMark& m) { bHeard.push_back(m); };
    HostSession host(*hostNet, cfg("Host"), hostCb);
    REQUIRE(host.start(27015));
    auto aNet = makeLoopbackTransport(hub), bNet = makeLoopbackTransport(hub);
    ClientSession a(*aNet, cfg("A"), aCb), b(*bNet, cfg("B"), bCb);
    Tick now = 0;
    auto pump = [&] {
        for (int i = 0; i < 3; ++i) {
            ++now;
            host.update(now);
            a.update(now);
            b.update(now);
        }
    };
    host.sendCampaign(0, "Host", false);  // no campaign: nothing is told
    host.sendCampaign(0xC0FFEE, "A host with a name longer than thirty-two bytes", false);
    a.join("host");
    pump();
    REQUIRE(a.state() == ClientSession::State::InSession);
    REQUIRE(aHeard.size() == 1);
    CHECK(aHeard[0].campaign == 0xC0FFEE);
    CHECK(!aHeard[0].saved);
    CHECK(aHeard[0].hostName.size() == 32);

    host.sendCampaign(0xC0FFEE, "Host", true);  // the host's game saved
    host.sendCampaign(0xC0FFEE, "Host", true);
    pump();
    REQUIRE(aHeard.size() == 3);
    CHECK((aHeard[1] == CampaignMark{0xC0FFEE, 1, true, "Host"}));
    CHECK((aHeard[2] == CampaignMark{0xC0FFEE, 2, true, "Host"}));

    // Who joins later hears which game it is, not "save now".
    b.join("host");
    pump();
    REQUIRE(bHeard.size() == 1);
    CHECK((bHeard[0] == CampaignMark{0xC0FFEE, 2, false, "Host"}));
    CHECK(aHeard.size() == 3);
    CHECK(hostHeard.empty());

    const auto back = decode(encode(CampaignMark{0x1122334455667788ull, 9, true, "Nick"}));
    REQUIRE(back.has_value());
    CHECK((std::get<CampaignMark>(*back) == CampaignMark{0x1122334455667788ull, 9, true, "Nick"}));
    CHECK(isReliable(CampaignMark{}));
    CHECK(decode(encode(CampaignMark{1, 0, false, std::string(40, 'x')})).has_value());  // cut to 32 on the way out
}
