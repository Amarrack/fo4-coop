// Headless bot: hosts or joins a session without the game, walking in a circle.
// Lets us test the protocol, NAT setups and soak runs without four copies of Fallout 4.
//
//   wp_bot host [--port 27015] [--seconds 0]
//   wp_bot join 192.168.1.20:27015 [--name Bot1] [--seconds 60]
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>

#include "wp/session.h"

using namespace wp;

namespace {

struct Args {
    bool host = false;
    std::string address;
    std::string name = "Bot";
    std::uint16_t port = 27015;
    int seconds = 0;  // 0 = run until killed
};

bool parse(int argc, char** argv, Args& a) {
    if (argc < 2) return false;
    if (!std::strcmp(argv[1], "host")) a.host = true;
    else if (!std::strcmp(argv[1], "join") && argc >= 3) a.address = argv[2];
    else return false;
    for (int i = a.host ? 2 : 3; i + 1 < argc; i += 2) {
        if (!std::strcmp(argv[i], "--port")) a.port = static_cast<std::uint16_t>(std::atoi(argv[i + 1]));
        else if (!std::strcmp(argv[i], "--name")) a.name = argv[i + 1];
        else if (!std::strcmp(argv[i], "--seconds")) a.seconds = std::atoi(argv[i + 1]);
        else return false;
    }
    return true;
}

ActorState walk(NetId id, Tick t, float radius, Vec3 center = {}) {
    const float w = 0.5f;  // rad/s
    const float s = static_cast<float>(t) / kTickRate;
    ActorState st;
    st.id = id;
    st.tick = t;
    st.pos = {center.x + radius * std::cos(w * s), center.y + radius * std::sin(w * s), center.z};
    st.vel = {-radius * w * std::sin(w * s), radius * w * std::cos(w * s), 0};
    st.yaw = std::fmod(w * s + 1.5708f, 6.28318f);
    st.health = 1.0f;
    return st;
}

SessionCallbacks printer() {
    SessionCallbacks cb;
    cb.onPlayerJoined = [](const PlayerInfo& p, NetId av) {
        std::printf("[join] player %u \"%s\" avatar %u\n", p.id, p.name.c_str(), av);
    };
    cb.onPlayerLeft = [](PlayerId id) { std::printf("[left] player %u\n", id); };
    cb.onChat = [](const Chat& c) { std::printf("[chat] %u: %s\n", c.from, c.text.c_str()); };
    cb.onRejected = [](const Reject& r) {
        std::printf("[rejected] %s %s\n", toString(r.reason), r.detail.c_str());
    };
    return cb;
}

}  // namespace

int main(int argc, char** argv) {
    Args a;
    if (!parse(argc, argv, a)) {
        std::fprintf(stderr, "usage: wp_bot host [--port N] [--seconds N]\n"
                             "       wp_bot join HOST:PORT [--name NAME] [--seconds N]\n");
        return 2;
    }

    auto net = makeEnetTransport();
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
            std::fprintf(stderr, "could not listen on UDP %u\n", a.port);
            return 1;
        }
        std::printf("hosting on UDP %u\n", a.port);
        Tick last = 0;
        while (stopAt == 0 || last < stopAt) {
            const Tick t = elapsedTicks();
            if (t != last) {
                host.update(t);
                host.publish(walk(host.avatar(), t, 300.0f));
                if (t / (kTickRate * 5) != last / (kTickRate * 5))
                    std::printf("[status] %zu players, %zu forged snapshots dropped\n",
                                host.players().size(), host.droppedSnapshots());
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
        std::fprintf(stderr, "bad address %s\n", a.address.c_str());
        return 1;
    }
    std::printf("joining %s as %s\n", a.address.c_str(), a.name.c_str());
    Tick last = 0;
    bool announced = false;
    while (stopAt == 0 || last < stopAt) {
        const Tick t = elapsedTicks();
        if (t != last) {
            guest.update(t);
            if (guest.state() == ClientSession::State::Rejected ||
                guest.state() == ClientSession::State::Disconnected) {
                std::printf("session ended\n");
                return 1;
            }
            if (guest.state() == ClientSession::State::InSession) {
                if (!announced) {
                    std::printf("in session as player %u, avatar %u\n", guest.playerId(), guest.avatar());
                    guest.sendChat("hello from " + a.name);
                    announced = true;
                }
                // Where the host is, 3 ticks (100 ms) in the past.
                auto host = guest.sampleRemote(hostAvatar, t - 3.0);
                if (host) guest.publish(walk(guest.avatar(), t, 150.0f + 50.0f * guest.playerId(), host->pos));
                if (t % (kTickRate * 5) == 0 && host)
                    std::printf("[host avatar] x=%.0f y=%.0f, bot circling at %.0f units\n", host->pos.x,
                                host->pos.y, 150.0f + 50.0f * guest.playerId());
            }
            last = t;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    guest.leave();
    guest.update(last + 1);
    return 0;
}
