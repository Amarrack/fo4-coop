#include "coop_service.h"

#include <atomic>
#include <chrono>
#include <mutex>
#include <optional>
#include <thread>

#include "main_thread.h"
#include "puppets.h"
#include "wp/session.h"

namespace wp::plugin {

struct CoopService::Impl {
    Settings          settings;
    std::jthread      worker;
    std::mutex        mtx;
    ActorState        local;          // written by the game thread, read by the worker
    std::atomic<bool> localFresh = false;

    void run(std::stop_token stop);
    void requestLocalSample(NetId avatar, Tick tick);
};

CoopService& CoopService::get() {
    static CoopService s;
    return s;
}

CoopService::~CoopService() { stop(); }

void CoopService::start(const Settings& s) {
    if (impl_ || s.mode == "off") return;
    impl_ = std::make_unique<Impl>();
    impl_->settings = s;
    Puppets::get().setBaseForm(s.puppetBase);
    impl_->worker = std::jthread([impl = impl_.get()](std::stop_token st) { impl->run(st); });
    REX::INFO("co-op: started in {} mode", s.mode);
}

void CoopService::stop() {
    if (!impl_) return;
    impl_->worker.request_stop();
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_.reset();
}

// Queues a read of the player's position on the game thread.
void CoopService::Impl::requestLocalSample(NetId avatar, Tick tick) {
    main_thread::post([this, avatar, tick] {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;
        const auto p = player->GetPosition();
        std::scoped_lock lock(mtx);
        local.id = avatar;
        local.tick = tick;
        local.pos = {p.x, p.y, p.z};
        local.yaw = player->data.angle.z;
        local.health = 1.0f;  // Phase 1: read the health actor value
        localFresh = true;
    });
}

void CoopService::Impl::run(std::stop_token stop) {
    auto net = makeEnetTransport();
    SessionConfig cfg;
    cfg.playerName = settings.name;
    // Phase 1: fill gameVersion from REL::Module and loadOrderHash from the data handler.

    SessionCallbacks cb;
    cb.onPlayerJoined = [](const PlayerInfo& p, NetId av) {
        REX::INFO("co-op: {} joined as player {} (avatar {})", p.name, static_cast<int>(p.id), av);
    };
    cb.onPlayerLeft = [](PlayerId id) { REX::INFO("co-op: player {} left", static_cast<int>(id)); };
    cb.onRejected = [](const Reject& r) { REX::WARN("co-op: rejected: {} {}", toString(r.reason), r.detail); };
    cb.onChat = [](const Chat& c) { REX::INFO("co-op chat {}: {}", static_cast<int>(c.from), c.text); };

    std::optional<HostSession> host;
    std::optional<ClientSession> guest;
    if (settings.mode == "host") {
        host.emplace(*net, cfg, cb);
        if (!host->start(settings.port)) {
            REX::ERROR("co-op: could not listen on UDP {}", settings.port);
            return;
        }
    } else {
        guest.emplace(*net, cfg, cb);
        if (!guest->join(settings.address)) {
            REX::ERROR("co-op: bad address {}", settings.address);
            return;
        }
    }

    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    const auto period = std::chrono::milliseconds(1000 / kTickRate);
    auto next = t0;
    while (!stop.stop_requested()) {
        const Tick tick = static_cast<Tick>((clock::now() - t0) / period) + 1;
        const NetId avatar = host ? host->avatar() : guest->avatar();

        if (host) host->update(tick);
        else guest->update(tick);

        if (localFresh.exchange(false)) {
            ActorState s;
            {
                std::scoped_lock lock(mtx);
                s = local;
            }
            if (host) host->publish(s);
            else guest->publish(s);
        }
        if (avatar != kInvalidNetId) requestLocalSample(avatar, tick);

        // Draw other players 100 ms in the past so there are always two snapshots to blend.
        std::vector<RemoteView> remotes;
        const double renderTick = tick - 3.0;
        const auto& reg = host ? host->registry() : guest->registry();
        for (NetId id : host ? host->remoteAvatars() : guest->remoteAvatars()) {
            auto s = host ? host->sampleRemote(id, renderTick) : guest->sampleRemote(id, renderTick);
            if (!s) continue;
            s->id = id;
            std::string name;
            if (const auto* e = reg.find(id)) {
                if (host) {
                    for (const auto& p : host->players())
                        if (p.id == e->owner) name = p.name;
                } else if (auto n = guest->players().find(e->owner); n != guest->players().end()) {
                    name = n->second;
                }
            }
            remotes.push_back({*s, std::move(name)});
        }
        main_thread::post([remotes = std::move(remotes)] { Puppets::get().sync(remotes); });

        next += period;
        std::this_thread::sleep_until(next);
    }
    if (guest) guest->leave();
    main_thread::post([] { Puppets::get().clear(); });
}

}  // namespace wp::plugin
