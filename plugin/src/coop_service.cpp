#include "coop_service.h"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <format>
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
    // Game-thread only: the previous sample, for velocity and teleport detection.
    std::optional<ActorState> lastLocal;
    std::vector<RE::BSFixedString> animFloats, animBools;  // names from the INI
    bool              animLogged = false;
    std::uint8_t      ownDifficulty = kDifficultyNormal;  // read on the game thread at start
    bool              difficultyChecked = false;          // worker only

    void run(std::stop_token stop);
    void requestLocalSample(NetId avatar, Tick tick);
    void sampleAnimation(RE::PlayerCharacter* player, ActorState& s);
};

// Reads the configured behavior graph variables from the player. Names that the graph
// lacks read as 0. The first call logs which names exist, to help pick the right ones.
void CoopService::Impl::sampleAnimation(RE::PlayerCharacter* player, ActorState& s) {
    if (animFloats.empty() && animBools.empty()) {
        for (const auto& n : settings.animFloats)
            if (animFloats.size() < static_cast<std::size_t>(kMaxAnimFloats)) animFloats.emplace_back(n.c_str());
        for (const auto& n : settings.animBools)
            if (animBools.size() < 16) animBools.emplace_back(n.c_str());
    }
    s.animCount = static_cast<std::uint8_t>(animFloats.size());
    for (std::size_t i = 0; i < animFloats.size(); ++i) {
        float v = 0.f;
        const bool ok = player->GetGraphVariableImplFloat(animFloats[i], v);
        s.anim[i] = v;
        if (!animLogged) REX::INFO("co-op: anim float {} {}", animFloats[i].c_str(), ok ? "found" : "MISSING");
    }
    for (std::size_t i = 0; i < animBools.size(); ++i) {
        bool v = false;
        const bool ok = player->GetGraphVariableImplBool(animBools[i], v);
        if (v) s.animBools |= static_cast<std::uint16_t>(1u << i);
        if (!animLogged) REX::INFO("co-op: anim bool {} {}", animBools[i].c_str(), ok ? "found" : "MISSING");
    }
    animLogged = true;
}

CoopService& CoopService::get() {
    static CoopService s;
    return s;
}

CoopService::~CoopService() { stop(); }

void CoopService::start(const Settings& s) {
    if (impl_ || s.mode == "off") return;
    impl_ = std::make_unique<Impl>();
    impl_->settings = s;
    if (auto* player = RE::PlayerCharacter::GetSingleton())  // start() runs on the game thread
        impl_->ownDifficulty = static_cast<std::uint8_t>(player->GetDifficultyLevel());
    Puppets::get().configure(s);
    impl_->worker = std::jthread([impl = impl_.get()](std::stop_token st) { impl->run(st); });
    REX::INFO("co-op: started in {} mode", s.mode);
}

void CoopService::stop() {
    if (!impl_) return;
    impl_->worker.request_stop();
    if (impl_->worker.joinable()) impl_->worker.join();
    impl_.reset();
}

// Queues a read of the player's state on the game thread.
void CoopService::Impl::requestLocalSample(NetId avatar, Tick tick) {
    main_thread::post([this, avatar, tick] {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player) return;
        const auto p = player->GetPosition();

        ActorState s;
        s.id = avatar;
        s.tick = tick;
        s.pos = {p.x, p.y, p.z};
        s.yaw = player->data.angle.z;

        if (lastLocal && tick > lastLocal->tick) {
            const Vec3 d = s.pos - lastLocal->pos;
            const float dist = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
            if (dist > SnapshotBuffer::kSnapDistance) {
                s.flags |= ActorFlags::kTeleported;  // load door, fast travel, coc
            } else {
                s.vel = d * (static_cast<float>(kTickRate) / static_cast<float>(tick - lastLocal->tick));
            }
        }
        const float speed = std::sqrt(s.vel.x * s.vel.x + s.vel.y * s.vel.y);
        s.locomotion = speed < 15.f ? 0 : speed < 160.f ? 1 : speed < 420.f ? 2 : 3;

        if (player->IsSneaking()) s.flags |= ActorFlags::kSneaking;
        if (player->GetWeaponMagicDrawn()) s.flags |= ActorFlags::kWeaponDrawn;

        if (settings.animSync) sampleAnimation(player, s);

        s.health = 1.0f;
        if (auto* avs = RE::ActorValue::GetSingleton(); avs && avs->health) {
            const float maxHp = player->GetPermanentActorValue(*avs->health);
            if (maxHp > 0.f) s.health = std::clamp(player->GetActorValue(*avs->health) / maxHp, 0.f, 1.f);
        }
        lastLocal = s;

        std::scoped_lock lock(mtx);
        local = s;
        localFresh = true;
    });
}

namespace {
const char* difficultyName(std::uint8_t d) {
    static constexpr const char* names[] = {"Very Easy", "Easy", "Normal", "Hard", "Very Hard", "Survival (legacy)", "Survival"};
    return d < std::size(names) ? names[d] : "Unknown";
}
}  // namespace

void CoopService::Impl::run(std::stop_token stop) {
    auto net = makeEnetTransport();
    SessionConfig cfg;
    cfg.playerName = settings.name;
    cfg.difficulty = ownDifficulty;  // only used when hosting: the host's difficulty owns the session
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

        // The host's difficulty owns the session. Phase 1 detects and warns; switching the
        // guest's game automatically needs the engine's difficulty setter, still being located.
        if (guest && !difficultyChecked && guest->state() == ClientSession::State::InSession) {
            difficultyChecked = true;
            const auto hostD = guest->hostDifficulty();
            REX::INFO("co-op: host difficulty {} ({}), ours {} ({})", hostD, difficultyName(hostD), ownDifficulty,
                      difficultyName(ownDifficulty));
            if (hostD != ownDifficulty) {
                main_thread::post([hostD] {
                    const auto msg = std::format("Co-op: the host plays on {}. Their difficulty applies to this session.",
                                                 difficultyName(hostD));
                    RE::SendHUDMessage::ShowHUDMessage(msg.c_str(), nullptr, false, true);
                });
            }
        }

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

        // Draw other players a little in the past (the delay adapts to each sender's jitter)
        // so there are always two snapshots to blend.
        std::vector<RemoteView> remotes;
        const auto& reg = host ? host->registry() : guest->registry();
        for (NetId id : host ? host->remoteAvatars() : guest->remoteAvatars()) {
            auto s = host ? host->sampleRemoteNow(id, tick) : guest->sampleRemoteNow(id, tick);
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
