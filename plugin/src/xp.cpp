#include "xp.h"
#include "diag.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "anim_drive.h"
#include "crash_log.h"
#include "rtti_peek.h"

namespace wp::plugin::xp {
namespace {

using clock = std::chrono::steady_clock;
constexpr std::uint32_t kPlayerRef = 0x00000014;

std::atomic<bool> g_on{true}, g_installed{false};

struct Kill {
    clock::time_point at{};
    std::string       name;
    const char*       who = "";  // "us", "a guest's hit", "a stand-in"
};
std::mutex                              g_mtx;    // g_kills
std::unordered_map<std::uint32_t, Kill> g_kills;  // by the dying actor's reference id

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

RE::Actor* creditFor(bool party) {
    if (!party || !enabled()) return nullptr;
    ++g_credited;
    return RE::PlayerCharacter::GetSingleton();
}

void onFrame() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* avs = RE::ActorValue::GetSingleton();
    if (!player || !player->parentCell || !avs || !avs->experience) return;
    const float now = player->GetActorValue(*avs->experience);
    if (g_lastXp < 0.f || now < g_lastXp) {  // first look, or a load
        g_lastXp = now;
        return;
    }
    const float gained = now - g_lastXp;
    if (gained < 0.5f) return;
    g_lastXp = now;
    g_gained = g_gained.load() + gained;
    ++g_raises;
    if (g_logs >= 300) return;
    ++g_logs;
    // Name the kill it most likely came from: the newest one of the last two seconds.
    std::string from;
    {
        std::scoped_lock lock(g_mtx);
        const auto t = clock::now();
        const Kill* best = nullptr;
        for (const auto& [id, k] : g_kills)
            if (t - k.at < std::chrono::seconds(2) && (!best || k.at > best->at)) best = &k;
        if (best) from = std::format("; right after the party killed {} (by {})", best->name, best->who);
    }
    LOG_I(Sync, "xp: our XP {:.0f} -> {:.0f} (+{:.0f}){}", now - gained, now, gained, from);
}

void clear() {
    std::scoped_lock lock(g_mtx);
    g_kills.clear();
}

std::vector<std::string> debugLines() {
    std::vector<std::string> lines;
    lines.push_back(std::format("xp: xp_share {}; {} party kills seen, {} of our copies killed in our name, {} other "
                                "deaths; our XP +{:.0f} in {} steps since the game started",
                                g_on.load(), g_partyKills.load(), g_credited.load(), g_otherDeaths.load(), g_gained.load(),
                                g_raises.load()));
    return lines;
}

}  // namespace wp::plugin::xp
