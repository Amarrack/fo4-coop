// Headless bot: hosts or joins a session without the game, walking in a circle.
// Lets us test the protocol, NAT setups and soak runs without four copies of Fallout 4.
//
//   wp_bot host [--port 27015] [--seconds 0]
//   wp_bot join 192.168.1.20:27015 [--name Bot1] [--seconds 60] [--pattern circle]
//
// Patterns (join mode, all around the host's character):
//   circle    walk in a circle (default)
//   follow    trail a few steps behind the host
//   wander    stroll to random spots nearby, pausing between them
//   sneak     circle slowly while sneaking
//   combat    circle with the weapon drawn, taking and healing damage
//   teleport  circle, and jump 50 m away and back every 20 s (tests snapping)
//   tour      every pattern in turn, 30 s each
//
// The bot copies the host's look and gear as its own (--no-copy turns it off), so
// its stand-in should look like the host's character, in the host's clothes.
//
// Bad network on purpose: --lag MS --jitter MS --loss PERCENT
//
// Logging: every line goes to the console and to wp_bot-ROLE-YYYYMMDD-HHMMSS.log (in
// --log-dir, default the current folder; host or join-NAME in the name), with the same timestamp format as the
// plugin's log, so the two can be read side by side. --log-level trace|debug|info
// (default debug; trace also lists every packet).
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <thread>

#include "wp/diagnostics.h"
#include "wp/session.h"

using namespace wp;

namespace {

// ---- log: console + file, same timestamps as the plugin ----
std::FILE* g_logFile = nullptr;
LogLevel g_logLevel = LogLevel::Debug;

std::string stamp(bool forFileName) {
    using namespace std::chrono;
    const auto now = system_clock::now();
    const auto t = system_clock::to_time_t(now);
    const auto ms = duration_cast<milliseconds>(now.time_since_epoch()).count() % 1000;
    std::tm tm{};
#ifdef _WIN32
    localtime_s(&tm, &t);
#else
    localtime_r(&t, &tm);
#endif
    char buf[64];
    if (forFileName) std::strftime(buf, sizeof buf, "%Y%m%d-%H%M%S", &tm);
    else {
        std::strftime(buf, sizeof buf, "%Y-%m-%d %H:%M:%S", &tm);
        std::snprintf(buf + std::strlen(buf), sizeof buf - std::strlen(buf), ".%03d", static_cast<int>(ms));
    }
    return buf;
}

void writeLine(LogLevel level, const char* cat, const std::string& text) {
    if (level < g_logLevel) return;
    const char lv = "TDIWEO"[static_cast<int>(level)];
    const std::string line = "[" + stamp(false) + "] [" + lv + "] [" + cat + "] " + text + "\n";
    std::fputs(line.c_str(), level >= LogLevel::Warn ? stderr : stdout);
    if (g_logFile) {
        std::fputs(line.c_str(), g_logFile);
        std::fflush(g_logFile);
    }
}

#if defined(__GNUC__)
__attribute__((format(printf, 1, 2)))
#endif
void logf(const char* fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    std::vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    std::string text = buf;
    while (!text.empty() && text.back() == '\n') text.pop_back();
    writeLine(LogLevel::Info, "bot", text);
}

struct Args {
    bool host = false;
    std::string address;
    std::string name = "Bot";
    std::uint16_t port = 27015;
    int seconds = 0;  // 0 = run until killed
    std::string pattern = "circle";
    bool copyHost = true;
    Impairment net;
    std::string logDir = ".";
    std::string logLevel = "debug";
};

bool parse(int argc, char** argv, Args& a) {
    if (argc < 2) return false;
    if (!std::strcmp(argv[1], "host")) a.host = true;
    else if (!std::strcmp(argv[1], "join") && argc >= 3) a.address = argv[2];
    else return false;
    for (int i = a.host ? 2 : 3; i < argc; ++i)
        if (!std::strcmp(argv[i], "--no-copy")) a.copyHost = false;
    for (int i = a.host ? 2 : 3; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--no-copy")) {
            --i;  // a flag without a value
            continue;
        }
        if (!std::strcmp(argv[i], "--port")) a.port = static_cast<std::uint16_t>(std::atoi(argv[i + 1]));
        else if (!std::strcmp(argv[i], "--name")) a.name = argv[i + 1];
        else if (!std::strcmp(argv[i], "--log-dir")) a.logDir = argv[i + 1];
        else if (!std::strcmp(argv[i], "--log-level")) a.logLevel = argv[i + 1];
        else if (!std::strcmp(argv[i], "--seconds")) a.seconds = std::atoi(argv[i + 1]);
        else if (!std::strcmp(argv[i], "--pattern")) a.pattern = argv[i + 1];
        else if (!std::strcmp(argv[i], "--lag")) a.net.latencyMs = std::atof(argv[i + 1]);
        else if (!std::strcmp(argv[i], "--jitter")) a.net.jitterMs = std::atof(argv[i + 1]);
        else if (!std::strcmp(argv[i], "--loss")) a.net.lossPercent = std::atof(argv[i + 1]);
        else return false;
    }
    return true;
}

// The game's heading: 0 = north (+y), increasing clockwise, in radians 0..2pi.
float headingOf(Vec3 v) {
    float h = std::atan2(v.x, v.y);
    if (h < 0) h += 6.28318f;
    return h;
}

ActorState walk(NetId id, Tick t, float radius, Vec3 center = {}) {
    const float w = 0.5f;  // rad/s
    const float s = static_cast<float>(t) / kTickRate;
    ActorState st;
    st.id = id;
    st.tick = t;
    st.pos = {center.x + radius * std::cos(w * s), center.y + radius * std::sin(w * s), center.z};
    st.vel = {-radius * w * std::sin(w * s), radius * w * std::cos(w * s), 0};
    st.yaw = headingOf(st.vel);
    st.health = 1.0f;
    return st;
}

// Fills in what the game would send: locomotion, the Speed/Direction graph floats
// (the plugin's default anim_floats), from the velocity.
void finish(ActorState& st) {
    const float speed = std::sqrt(st.vel.x * st.vel.x + st.vel.y * st.vel.y);
    st.locomotion = speed < 15.f ? 0 : speed < 160.f ? 1 : speed < 420.f ? 2 : 3;
    st.animCount = 2;
    st.anim[0] = speed;  // Speed
    st.anim[1] = 0.0f;   // Direction: always walking forward
}

const char* kTour[] = {"circle", "follow", "wander", "sneak", "combat", "teleport"};

struct Wander {
    Vec3 target{};
    Vec3 pos{};
    Tick restUntil = 0;
    float yaw = 0;
    std::uint32_t seed = 12345;
    float next() {  // 0..1
        seed = seed * 1664525u + 1013904223u;
        return static_cast<float>(seed >> 8) / static_cast<float>(1u << 24);
    }
};

ActorState movePattern(const std::string& pattern, NetId id, Tick t, float radius, Vec3 host, float hostYaw,
                       Wander& wander) {
    if (pattern == "tour") {
        const auto idx = (t / (kTickRate * 30)) % std::size(kTour);
        return movePattern(kTour[idx], id, t, radius, host, hostYaw, wander);
    }
    ActorState st;
    if (pattern == "follow") {
        // 150 units behind the host, facing the same way.
        st.id = id;
        st.tick = t;
        st.pos = {host.x - 150.f * std::sin(hostYaw), host.y - 150.f * std::cos(hostYaw), host.z};
        st.yaw = hostYaw;
        st.health = 1.0f;
    } else if (pattern == "wander") {
        st.id = id;
        st.tick = t;
        st.health = 1.0f;
        if (wander.pos.x == 0 && wander.pos.y == 0) wander.pos = wander.target = host;
        const Vec3 d = wander.target - wander.pos;
        const float dist = std::sqrt(d.x * d.x + d.y * d.y);
        if (t < wander.restUntil) {
            // standing still
        } else if (dist < 10.f) {
            const float ang = wander.next() * 6.28318f;
            const float r = 200.f + wander.next() * 600.f;
            wander.target = {host.x + r * std::cos(ang), host.y + r * std::sin(ang), host.z};
            wander.restUntil = t + static_cast<Tick>(kTickRate * (1 + wander.next() * 3));
        } else {
            const float step = std::min(dist, 130.f / kTickRate);  // walking pace
            wander.pos = wander.pos + d * (step / dist);
            st.vel = d * (130.f / dist);
            wander.yaw = headingOf(st.vel);
        }
        st.yaw = wander.yaw;
        wander.pos.z = host.z;
        st.pos = wander.pos;
    } else {
        st = walk(id, t, radius, host);
        if (pattern == "sneak") {
            st = walk(id, t / 3, radius, host);  // a third of the pace
            st.tick = t;
            st.vel = st.vel * (1.0f / 3.0f);
            st.flags |= ActorFlags::kSneaking;
        } else if (pattern == "combat") {
            st.flags |= ActorFlags::kWeaponDrawn;
            // Health drains to 20% over 10 s, then heals: watch the party frame.
            const float phase = std::fmod(static_cast<float>(t) / (kTickRate * 20), 1.0f);
            st.health = phase < 0.5f ? 1.0f - 1.6f * phase : 0.2f + 1.6f * (phase - 0.5f);
        } else if (pattern == "teleport") {
            const auto period = static_cast<Tick>(kTickRate * 20);
            if ((t / period) % 2 == 1) st.pos.x += 3500.f;  // 50 m away
            if (t % period == 0) st.flags |= ActorFlags::kTeleported;
        }
    }
    finish(st);
    return st;
}

SessionCallbacks printer() {
    SessionCallbacks cb;
    cb.onPlayerJoined = [](const PlayerInfo& p, NetId av) {
        logf("[join] player %u \"%s\" avatar %u\n", p.id, p.name.c_str(), av);
    };
    cb.onPlayerLeft = [](PlayerId id) { logf("[left] player %u\n", id); };
    cb.onChat = [](const Chat& c) { logf("[chat] %u: %s\n", c.from, c.text.c_str()); };
    cb.onRejected = [](const Reject& r) {
        logf("[rejected] %s %s\n", toString(r.reason), r.detail.c_str());
    };
    cb.onLog = [](LogLevel l, const std::string& text) { writeLine(l, "net", text); };
    cb.onPacket = [](const PacketTrace& p) {
        if (g_logLevel > LogLevel::Trace) return;
        writeLine(LogLevel::Trace, "pkt", std::string(p.outgoing ? "out " : "in  ") + "player " +
                                              std::to_string(p.player) + " " + msgTypeName(p.type) + " " +
                                              std::to_string(p.bytes) + " bytes" +
                                              (p.outgoing ? (p.channel == Channel::Reliable ? " reliable" : " unreliable") : ""));
    };
    return cb;
}

std::string linkText(const LinkStats& s) {
    char buf[200];
    std::snprintf(buf, sizeof buf, "player %u: rtt %.0f ms (avg %.0f, jitter %.0f), loss %.0f%%, %llu/%llu packets, %llu/%llu KB in/out",
                  s.player, s.rttMs, s.rttAvgMs, s.jitterMs, s.lossPercent,
                  static_cast<unsigned long long>(s.packetsIn), static_cast<unsigned long long>(s.packetsOut),
                  static_cast<unsigned long long>(s.bytesIn / 1024), static_cast<unsigned long long>(s.bytesOut / 1024));
    return buf;
}

}  // namespace

int main(int argc, char** argv) {
    Args a;
    if (!parse(argc, argv, a)) {
        std::fprintf(stderr, "usage: wp_bot host [--port N] [--seconds N] [--lag MS] [--jitter MS] [--loss PCT]\n"
                             "       wp_bot join HOST:PORT [--name NAME] [--seconds N] [--pattern NAME] [--no-copy]\n"
                             "                 [--lag MS] [--jitter MS] [--loss PCT]\n"
                             "       [--log-dir DIR] [--log-level trace|debug|info]\n"
                             "patterns: circle follow wander sneak combat teleport tour\n");
        return 2;
    }

    g_logLevel = parseLogLevel(a.logLevel, LogLevel::Debug);
    {
        std::error_code ec;
        std::filesystem::create_directories(a.logDir, ec);
        const auto path = (std::filesystem::path(a.logDir) /
                           ("wp_bot-" + (a.host ? std::string("host") : "join-" + a.name) + "-" + stamp(true) + ".log"))
                              .string();
        g_logFile = std::fopen(path.c_str(), "w");
        logf("wp_bot, protocol %u, log level %s, log file %s", kProtocolVersion, toString(g_logLevel),
             g_logFile ? path.c_str() : "(could not open)");
        std::string cmd;
        for (int i = 0; i < argc; ++i) cmd += std::string(i ? " " : "") + argv[i];
        logf("command line: %s", cmd.c_str());
    }

    auto net = makeEnetTransport();
    if (a.net.latencyMs > 0 || a.net.jitterMs > 0 || a.net.lossPercent > 0) {
        logf("simulating %.0f ms lag, %.0f ms jitter, %.0f%% loss\n", a.net.latencyMs, a.net.jitterMs,
                    a.net.lossPercent);
        net = makeImpairedTransport(std::move(net), a.net);
    }
    SessionConfig cfg;
    cfg.playerName = a.host ? "HostBot" : a.name;

    const auto start = std::chrono::steady_clock::now();
    auto elapsedTicks = [&] {
        auto dt = std::chrono::steady_clock::now() - start;
        return static_cast<Tick>(std::chrono::duration_cast<std::chrono::milliseconds>(dt).count() * kTickRate / 1000) + 1;
    };
    const Tick stopAt = a.seconds > 0 ? static_cast<Tick>(a.seconds * kTickRate) : 0;

    if (a.host) {
        HostSession host(*net, cfg, printer());
        if (!host.start(a.port)) {
            logf("could not listen on UDP %u", a.port);
            return 1;
        }
        logf("hosting on UDP %u", a.port);
        Tick last = 0;
        while (stopAt == 0 || last < stopAt) {
            const Tick t = elapsedTicks();
            if (t != last) {
                host.update(t);
                auto st = walk(host.avatar(), t, 300.0f);
                finish(st);
                host.publish(st);
                if (t / (kTickRate * 5) != last / (kTickRate * 5)) {
                    logf("[status] %zu players, %zu forged snapshots dropped", host.players().size(),
                         host.droppedSnapshots());
                    for (const auto& l : host.linkStats()) logf("[link] %s", linkText(l).c_str());
                }
                last = t;
            }
            std::this_thread::sleep_for(std::chrono::milliseconds(2));
        }
        return 0;
    }

    // Walk circles around the host's character so the bot shows up next to them in game.
    NetId hostAvatar = kInvalidNetId;
    auto cb = printer();
    auto printJoin = cb.onPlayerJoined;
    cb.onPlayerJoined = [&](const PlayerInfo& p, NetId av) {
        if (p.id == kHostPlayer) hostAvatar = av;
        printJoin(p, av);
    };
    ClientSession guest(*net, cfg, cb);
    if (!guest.join(a.address)) {
        logf("bad address %s", a.address.c_str());
        return 1;
    }
    logf("joining %s as %s, pattern %s\n", a.address.c_str(), a.name.c_str(), a.pattern.c_str());
    Wander wander;
    std::string lastPattern;
    std::uint32_t copiedLook = 0, copiedGear = 0;
    Tick last = 0;
    bool announced = false;
    while (stopAt == 0 || last < stopAt) {
        const Tick t = elapsedTicks();
        if (t != last) {
            guest.update(t);
            if (guest.state() == ClientSession::State::Rejected ||
                guest.state() == ClientSession::State::Disconnected) {
                logf("session ended");
                return 1;
            }
            if (guest.state() == ClientSession::State::InSession) {
                if (!announced) {
                    logf("in session as player %u, avatar %u\n", guest.playerId(), guest.avatar());
                    guest.sendChat("hello from " + a.name);
                    announced = true;
                }
                if (a.copyHost) {
                    if (const auto* look = guest.appearanceOf(hostAvatar); look && look->revision != copiedLook) {
                        guest.publishAppearance(*look);
                        copiedLook = look->revision;
                        logf("[copy] wearing the host's face (%zu head parts)\n", look->headParts.size());
                    }
                    if (const auto* gear = guest.equipmentOf(hostAvatar); gear && gear->revision != copiedGear) {
                        guest.publishEquipment(*gear);
                        copiedGear = gear->revision;
                        logf("[copy] wearing the host's gear (%zu items)\n", gear->items.size());
                    }
                }
                // Where the host is, as smoothly as the game draws it.
                auto host = guest.sampleRemoteNow(hostAvatar, t);
                if (host) {
                    const float radius = 150.0f + 50.0f * guest.playerId();
                    guest.publish(movePattern(a.pattern, guest.avatar(), t, radius, host->pos, host->yaw, wander));
                    if (a.pattern == "tour") {
                        const std::string now = kTour[(t / (kTickRate * 30)) % std::size(kTour)];
                        if (now != lastPattern) {
                            logf("[tour] now: %s\n", now.c_str());
                            guest.sendChat("bot pattern: " + now);
                            lastPattern = now;
                        }
                    }
                }
                if (t % (kTickRate * 5) == 0 && host) {
                    logf("[host avatar] x=%.0f y=%.0f z=%.0f, bot circling at %.0f units", host->pos.x, host->pos.y,
                         host->pos.z, 150.0f + 50.0f * guest.playerId());
                    auto link = guest.linkStats();
                    link.player = kHostPlayer;
                    logf("[link] %s", linkText(link).c_str());
                }
            }
            last = t;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    guest.leave();
    guest.update(last + 1);
    return 0;
}
