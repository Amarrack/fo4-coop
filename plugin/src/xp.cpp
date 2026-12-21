#include "xp.h"
#include "diag.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "anim_drive.h"
#include "main_thread.h"
#include "wp/messages.h"
#include "crash_log.h"
#include "npcs.h"
#include "rtti_peek.h"

namespace wp::plugin::xp {
namespace {

using clock = std::chrono::steady_clock;
constexpr std::uint32_t kPlayerRef = 0x00000014;

std::atomic<bool> g_on{true}, g_installed{false}, g_weHost{false};

struct Kill {
    clock::time_point at{};
    std::string       name;
    const char*       who = "";  // "us", "a guest's hit", "a stand-in"
    bool              paid = false;  // our XP went up for it
};
std::mutex                              g_mtx;    // g_kills, g_out
std::unordered_map<std::uint32_t, Kill> g_kills;  // by the dying actor's reference id (ours)
std::vector<Paid>                       g_out;    // kill XP we were paid, to tell the others
clock::time_point                       g_takeAt{};  // last take(): a session is sending (g_mtx)

// Game thread. Kill XP for the actors our player was paid for (by our game, or by us
// after another player's word), by the HOST's id of the actor: never paid twice.
std::unordered_map<std::uint32_t, clock::time_point> g_paid;
struct Told {
    std::uint32_t     hostRef = 0;
    std::uint16_t     xp = 0;
    std::string       who;
    clock::time_point at{};
};
std::vector<Told> g_told;          // another player's game was paid; ours not yet
float             g_expect = 0.f;  // XP we gave by script that our XP has not shown yet
clock::time_point g_expectAt{};
constexpr auto    kWaitOwn = std::chrono::milliseconds(1500);  // for our own game to pay first
std::atomic<std::uint64_t> g_told_n{0}, g_paidByUs{0}, g_alreadyPaid{0}, g_sent{0};
std::atomic<int>           g_paidXp{0};

void markPaid(std::uint32_t hostRef, clock::time_point now) {
    if (g_paid.size() > 512)
        std::erase_if(g_paid, [&](const auto& kv) { return now - kv.second > std::chrono::minutes(10); });
    g_paid[hostRef] = now;
}

bool rewardXp(int amount) {
    auto* game = RE::GameVM::GetSingleton();
    auto  vm = game ? game->GetVM() : nullptr;
    if (!vm) return false;
    // Game.RewardPlayerXP(int auiXPAmount, bool abDirect): direct, so the number is the
    // one the killer's game paid, not changed again by our own perks.
    vm->DispatchStaticCall("Game", "RewardPlayerXP", RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{},
                           static_cast<std::int32_t>(amount), true);
    return true;
}

// For the log and the Debug tab (game thread).
float                      g_lastXp = -1.f;
int                        g_logs = 0;
std::atomic<float>         g_gained{0.f};
std::atomic<int>           g_raises{0};
std::atomic<std::uint64_t> g_partyKills{0}, g_otherDeaths{0}, g_credited{0};

std::string nameOf(RE::TESObjectREFR* ref) {
    auto* actor = ref ? ref->As<RE::Actor>() : nullptr;
    const auto* npc = actor ? actor->GetNPC() : nullptr;
    if (!npc) return ref ? std::format("{:08X}", ref->GetFormID()) : std::string("?");
    const auto name = RE::TESFullName::GetFullName(*npc);
    return name.empty() ? std::format("{:08X}", ref->GetFormID()) : std::format("{:08X} {}", ref->GetFormID(), name);
}

void remember(std::uint32_t id, std::string name, const char* who) {
    std::scoped_lock lock(g_mtx);
    const auto now = clock::now();
    if (g_kills.size() > 256)
        std::erase_if(g_kills, [&](const auto& kv) { return now - kv.second.at > std::chrono::minutes(2); });
    auto [it, fresh] = g_kills.try_emplace(id);
    if (!fresh) return;
    it->second = {now, std::move(name), who};
    ++g_partyKills;
}

// The game tells every sink when an actor starts dying and again when it is dead, with
// who killed it.
class Sink final : public RE::BSTEventSink<RE::TESDeathEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::TESDeathEvent& e, RE::BSTEventSource<RE::TESDeathEvent>*) override {
        auto* dying = e.actorDying.get();
        auto* killer = e.actorKiller.get();
        if (!dying || dying->GetFormID() == kPlayerRef) return RE::BSEventNotifyControl::kContinue;
        const char* who = nullptr;
        if (killer && killer->GetFormID() == kPlayerRef) who = "us";
        else if (auto* a = killer ? killer->As<RE::Actor>() : nullptr; a && anim_drive::standInBaseOf(a)) who = "a stand-in";
        if (who) remember(dying->GetFormID(), nameOf(dying), who);
        else if (e.dead) ++g_otherDeaths;
        return RE::BSEventNotifyControl::kContinue;
    }
};
Sink g_sink;

}  // namespace

void configure(const Settings& s) { g_on = s.xpShare; }

void setHost(bool weHost) { g_weHost = weHost; }

std::vector<Paid> take() {
    std::scoped_lock lock(g_mtx);
    g_takeAt = clock::now();
    return std::exchange(g_out, {});
}

void heard(std::uint32_t hostRef, std::uint16_t xp, const std::string& who) {
    if (!hostRef || !xp || !enabled()) return;
    ++g_told_n;
    const auto now = clock::now();
    if (g_paid.count(hostRef)) {
        ++g_alreadyPaid;
        LOG_D(Sync, "xp: {} was paid {} kill XP for {:08X}; our game already paid us for it", who, xp, hostRef);
        return;
    }
    for (const auto& t : g_told)
        if (t.hostRef == hostRef) return;  // a second word for the same kill
    if (g_told.size() < 128) g_told.push_back({hostRef, xp, who, now});
    LOG_D(Sync, "xp: {} was paid {} kill XP for {:08X}; ours pays the same if our game hasn't in {} ms", who, xp,
          hostRef, kWaitOwn.count());
}

bool enabled() { return g_on.load(std::memory_order_relaxed); }

void install() {
    if (g_installed.exchange(true)) return;
    const auto id = RE::ID::TESDeathEvent::GetEventSource;
    if (!crash_log::knowsId(id.id()) || !rtti::inGameImage(id.address())) {
        LOG_W(Sync, "xp: the Address Library has no death event (id {}); only a guest's hits count as party kills",
              id.id());
        return;
    }
    auto* source = RE::TESDeathEvent::GetEventSource();
    if (!source) {
        LOG_W(Sync, "xp: the game gave no death event source; only a guest's hits count as party kills");
        return;
    }
    source->RegisterSink(&g_sink);
    LOG_I(Sync, "xp: watching who kills what; xp_share {} (kill XP {})", g_on.load(),
          g_on.load() ? "paid to every player" : "only for whoever made the kill");
}

bool partyKill(std::uint32_t refForm) {
    std::scoped_lock lock(g_mtx);
    const auto it = g_kills.find(refForm);
    return it != g_kills.end() && clock::now() - it->second.at < std::chrono::minutes(2);
}

void notePartyKill(std::uint32_t refForm, const char* who) {
    auto* form = RE::TESForm::GetFormByID(refForm);
    remember(refForm, nameOf(form ? form->As<RE::TESObjectREFR>() : nullptr), who);
}

RE::Actor* creditFor(bool party, std::uint32_t ourRef) {
    if (!party || !enabled()) return nullptr;
    if (const auto hostRef = npcs::hostIdOf(ourRef, g_weHost.load()); hostRef && g_paid.count(hostRef)) {
        LOG_D(Sync, "xp: {:08X} dies by our script naming nobody: we were already paid for it", ourRef);
        return nullptr;
    }
    ++g_credited;
    return RE::PlayerCharacter::GetSingleton();
}

void onFrame() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* avs = RE::ActorValue::GetSingleton();
    if (!player || !player->parentCell || !avs || !avs->experience) return;
    const auto t = clock::now();
    const float now = player->GetActorValue(*avs->experience);
    if (g_lastXp < 0.f || now < g_lastXp) {  // first look, or a load
        g_lastXp = now;
        g_expect = 0.f;
    } else if (const float gained = now - g_lastXp; gained >= 0.5f) {
        g_lastXp = now;
        g_gained = g_gained.load() + gained;
        ++g_raises;
        // What we gave by script ourselves comes first; it is no kill of ours.
        float rest = gained;
        if (g_expect > 0.f) {
            const float mine = (std::min)(rest, g_expect);
            g_expect -= mine;
            rest -= mine;
        }
        // The rest: kill XP for the kills our player was named in just now (the game pays
        // in the same frame as the death), split evenly when several died at once.
        std::vector<std::pair<std::uint32_t, Kill*>> fresh;
        std::string from;
        {
            std::scoped_lock lock(g_mtx);
            if (rest >= 0.5f)
                for (auto& [id, k] : g_kills)
                    if (!k.paid && k.who != std::string_view("a stand-in") && t - k.at < std::chrono::seconds(2))
                        fresh.emplace_back(id, &k);
            const float each = fresh.empty() ? 0.f : rest / static_cast<float>(fresh.size());
            for (auto& [id, k] : fresh) {
                k->paid = true;
                const auto hostRef = npcs::hostIdOf(id, g_weHost.load());
                if (hostRef) markPaid(hostRef, t);
                const auto xp = static_cast<int>(std::lround(each));
                // Only while a session is sending: no old kills told when one starts.
                if (hostRef && xp > 0 && enabled() && t - g_takeAt < std::chrono::seconds(2) && g_out.size() < 128) {
                    g_out.push_back({hostRef, static_cast<std::uint16_t>((std::min)(xp, int(kMaxKillXp)))});
                    ++g_sent;
                }
                from += std::format("{}{} (by {}{})", from.empty() ? "; for " : ", ", k->name, k->who,
                                    hostRef ? std::format(", told as {:08X} +{}", hostRef, xp) : std::string());
            }
        }
        if (g_logs < 300) {
            ++g_logs;
            LOG_I(Sync, "xp: our XP {:.0f} -> {:.0f} (+{:.0f}{}){}", now - gained, now, gained,
                  rest < gained ? std::format(", {:.0f} of it given by us", gained - rest) : std::string(), from);
        }
    }
    if (g_expect > 0.f && t - g_expectAt > std::chrono::seconds(5)) g_expect = 0.f;  // a call that never paid

    // Kills another player's game paid for: our player gets the same, if our own game didn't.
    for (auto it = g_told.begin(); it != g_told.end();) {
        if (g_paid.count(it->hostRef)) {
            ++g_alreadyPaid;
            LOG_D(Sync, "xp: {:08X}: our own game paid us for it too", it->hostRef);
            it = g_told.erase(it);
            continue;
        }
        if (t - it->at < kWaitOwn) {
            ++it;
            continue;
        }
        markPaid(it->hostRef, t);
        const bool sent = rewardXp(it->xp);
        if (sent) {
            ++g_paidByUs;
            g_paidXp = g_paidXp.load() + it->xp;
            g_expect += it->xp;
            g_expectAt = t;
        }
        LOG_I(Sync, "xp: {} was paid {} kill XP for {:08X} and our game paid us nothing for it; we pay the same: {}",
              it->who, it->xp, it->hostRef, sent ? "call sent" : "NO script engine");
        it = g_told.erase(it);
    }
}

void clear() {
    {
        std::scoped_lock lock(g_mtx);
        g_kills.clear();
        g_out.clear();
    }
    // Game thread state: cleared there.
    main_thread::post([] {
        g_paid.clear();
        g_told.clear();
    });
}

std::vector<std::string> debugLines() {
    std::vector<std::string> lines;
    lines.push_back(std::format("xp: xp_share {}; {} party kills seen, {} of our copies killed in our name, {} other "
                                "deaths; our XP +{:.0f} in {} steps since the game started",
                                g_on.load(), g_partyKills.load(), g_credited.load(), g_otherDeaths.load(), g_gained.load(),
                                g_raises.load()));
    lines.push_back(std::format("xp: kill XP told to the others {} times; heard {} times ({} already paid by our game, "
                                "{} paid by us: +{} XP)",
                                g_sent.load(), g_told_n.load(), g_alreadyPaid.load(), g_paidByUs.load(), g_paidXp.load()));
    return lines;
}

}  // namespace wp::plugin::xp
