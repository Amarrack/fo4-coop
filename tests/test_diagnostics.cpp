#include <doctest/doctest.h>

#include <cstdio>
#include <fstream>
#include <memory>
#include <string>

#include "wp/diagnostics.h"
#include "wp/session.h"
#include "wp/zip_writer.h"

using namespace wp;

TEST_CASE("crc32 matches the standard check value") {
    const std::string s = "123456789";
    CHECK(crc32(reinterpret_cast<const std::uint8_t*>(s.data()), s.size()) == 0xCBF43926u);
}

TEST_CASE("a stored zip has a valid layout") {
    std::vector<ZipEntry> entries{{"logs/a.txt", {'h', 'i'}}, {"b.ini", {}}};
    const auto zip = buildZip(entries);
    // Local header signature first, end-of-central-directory signature 22 bytes from the end.
    REQUIRE(zip.size() > 22);
    CHECK(zip[0] == 0x50);
    CHECK(zip[1] == 0x4B);
    CHECK(zip[2] == 0x03);
    CHECK(zip[3] == 0x04);
    const auto eocd = zip.size() - 22;
    CHECK(zip[eocd] == 0x50);
    CHECK(zip[eocd + 1] == 0x4B);
    CHECK(zip[eocd + 2] == 0x05);
    CHECK(zip[eocd + 3] == 0x06);
    CHECK(zip[eocd + 10] == 2);  // two entries

#ifdef __linux__
    // If unzip is installed, let it verify every CRC.
    if (std::system("command -v unzip >/dev/null 2>&1") == 0) {
        const char* path = "wp_test_bundle.zip";
        std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(zip.data()),
                                                    static_cast<std::streamsize>(zip.size()));
        CHECK(std::system("unzip -tq wp_test_bundle.zip >/dev/null") == 0);
        std::remove(path);
    }
#endif
}

TEST_CASE("log levels parse and print") {
    CHECK((parseLogLevel("DEBUG", LogLevel::Info) == LogLevel::Debug));
    CHECK((parseLogLevel("warning", LogLevel::Info) == LogLevel::Warn));
    CHECK((parseLogLevel("nonsense", LogLevel::Info) == LogLevel::Info));
    CHECK(std::string(toString(LogLevel::Trace)) == "trace");
    CHECK(msgTypeName(static_cast<std::uint8_t>(MsgType::ActorSnapshot)) == "ActorSnapshot");
    CHECK(msgTypeName(200) == "type 200");
}

TEST_CASE("a link meter measures round trips and loss") {
    LinkMeter m;
    auto p1 = m.due(1000, 1000);
    REQUIRE(p1);
    CHECK_FALSE(m.due(1500, 1000));  // not due yet
    m.onPong(Pong{p1->seq, p1->sentMs}, 1080);
    CHECK(m.stats().rttMs == doctest::Approx(80));
    CHECK(m.stats().lossPercent == doctest::Approx(0));

    auto p2 = m.due(2000, 1000);
    REQUIRE(p2);
    m.expire(5100);  // no answer for 3.1 s: lost
    CHECK(m.stats().lossPercent == doctest::Approx(50));
    m.onPong(Pong{p2->seq, p2->sentMs}, 5200);  // too late: ignored
    CHECK(m.stats().pongsReceived == 1);
}

TEST_CASE("sessions measure round trips both ways and log what they decide") {
    auto hub = makeLoopbackHub();
    auto hostT = makeLoopbackTransport(hub);
    auto guestT = makeLoopbackTransport(hub);

    std::uint32_t clock = 10000;
    std::vector<std::string> hostLog;
    std::size_t tracedOut = 0;

    SessionConfig hc;
    hc.clockMs = [&] { return clock; };
    SessionCallbacks hcb;
    hcb.onLog = [&](LogLevel, const std::string& s) { hostLog.push_back(s); };
    hcb.onPacket = [&](const PacketTrace& t) { tracedOut += t.outgoing ? 1 : 0; };
    HostSession host(*hostT, hc, hcb);
    REQUIRE(host.start(27015));

    SessionConfig gc;
    gc.playerName = "Guest";
    gc.clockMs = [&] { return clock; };
    ClientSession guest(*guestT, gc);
    REQUIRE(guest.join("host"));

    Tick t = 0;
    for (int i = 0; i < 90; ++i) {  // 3 s of ticks, 40 ms of "time" each
        clock += 40;
        host.update(++t);
        guest.update(t);
    }
    REQUIRE(guest.state() == ClientSession::State::InSession);

    const auto links = host.linkStats();
    REQUIRE(links.size() == 1);
    CHECK(links[0].player == 1);
    CHECK(links[0].pongsReceived >= 2);
    CHECK(links[0].rttMs >= 0);
    CHECK(links[0].packetsOut > 0);
    CHECK(links[0].msgsOut[static_cast<std::uint8_t>(MsgType::Welcome)] == 1);
    CHECK(guest.linkStats().pongsReceived >= 2);
    CHECK(tracedOut > 0);

    bool sawJoin = false;
    for (const auto& line : hostLog) sawJoin |= line.find("joined as player 1") != std::string::npos;
    CHECK(sawJoin);
}

TEST_CASE("players with the same name (one Steam account on two PCs) stay distinct") {
    auto hub = makeLoopbackHub();
    auto hostT = makeLoopbackTransport(hub);
    auto aT = makeLoopbackTransport(hub);
    auto bT = makeLoopbackTransport(hub);

    SessionConfig hc;
    hc.playerName = "Nick";
    HostSession host(*hostT, hc);
    REQUIRE(host.start(27015));

    SessionConfig gc;
    gc.playerName = "Nick";  // same as the host, and as each other
    ClientSession a(*aT, gc), b(*bT, gc);
    REQUIRE(a.join("host"));
    REQUIRE(b.join("host"));
    for (Tick t = 1; t < 30; ++t) {
        host.update(t);
        a.update(t);
        b.update(t);
    }
    REQUIRE(a.state() == ClientSession::State::InSession);
    REQUIRE(b.state() == ClientSession::State::InSession);
    CHECK(a.playerId() != b.playerId());
    CHECK(a.avatar() != b.avatar());

    const auto players = host.players();
    REQUIRE(players.size() == 3);
    CHECK(players[0].name == "Nick");
    CHECK(players[1].name == "Nick (2)");
    CHECK(players[2].name == "Nick (3)");
    // Guests see the numbered names too.
    CHECK(b.players().at(players[1].id) == "Nick (2)");
}
