#include "legendary.h"
#include "diag.h"

#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "load_watch.h"
#include "npcs.h"
#include "objects.h"
#include "puppets.h"

namespace wp::plugin::legendary {
namespace {

using clock = std::chrono::steady_clock;

constexpr float         kRangeMeters = 90.0f;
constexpr std::uint32_t kEncTypeLegendary = 0x001CF26C;  // KYWD EncTypeLegendary
constexpr const char*   kScript = "AbLegendaryScript";
constexpr float         kThreshold = 0.5f;               // the script's HealthThreshhold on every record
// The ability's effect on a legendary record (MGEF) and the power-up spell its script casts
// (the script's LegendaryPowerUp property), from Fallout4.esm.
struct Power {
    std::uint32_t effect;
    std::uint32_t spell;
};
constexpr Power kPowers[] = {
    {0x001FA243, 0x001FA245},  // AbLegendaryDamageEffect      -> Legendary2xDmg
    {0x001FE6AD, 0x001FA245},  // AbLegendary2xDmgEffect       -> Legendary2xDmg
    {0x001FE6BB, 0x001FE6BA},  // AbLegendaryAccuracyEffect    -> LegendaryAccuracy
    {0x001FE6B5, 0x001FE6B4},  // AbLegendaryPoisonEffect      -> LegendaryPoison
    {0x001FE6B1, 0x001FE6AE},  // AbLegendaryRadioactiveEffect -> LegendaryRadioactive
};

std::atomic<bool> g_on{true}, g_hold{true}, g_installed{false}, g_active{false}, g_weHost{false};
std::mutex            g_mtx;  // g_out, g_debug
std::vector<Mutation> g_out;
std::vector<std::string> g_debug;

// Game thread only.
struct Seen {
    bool              told = false;      // host: its mutation was sent; guest: shown here
    bool              held = false;      // guest: its own script was told it has mutated already
    bool              holdLogged = false;
    bool              metLogged = false;
    clock::time_point guestHitAt{};      // host: a guest's hit landed
    clock::time_point lastSeen{};
};
std::unordered_map<std::uint32_t, Seen>          g_seen;     // by OUR reference id
std::unordered_map<std::uint32_t, std::uint32_t> g_mutated;  // guest: by the HOST's id -> power-up spell
clock::time_point g_lookAt{}, g_debugAt{};
std::uint64_t     g_met = 0, g_sent = 0, g_byGuestHit = 0, g_heard = 0, g_shown = 0, g_heldCount = 0, g_holdFailed = 0;
int               g_logs = 0;

std::string nameOf(RE::Actor* actor) {
    const auto* npc = actor ? actor->GetNPC() : nullptr;
    const auto name = npc ? RE::TESFullName::GetFullName(*npc) : std::string_view{};
    return name.empty() ? "unnamed" : std::string(name);
}

bool legendaryNpc(const RE::TESNPC* npc) {
    for (int depth = 0; npc && depth < 6; ++depth) {
        if (npc->HasKeywordID(kEncTypeLegendary)) return true;
        auto* tmpl = npc->baseTemplateForm;
        npc = tmpl ? tmpl->As<RE::TESNPC>() : nullptr;
    }
    return false;
}

// The running effect of the legendary ability on `actor`, and the power-up it would cast.
RE::ActiveEffect* abilityOf(RE::Actor* actor, std::uint32_t& spell) {
    auto* list = actor->GetActiveEffectList();
    if (!list) return nullptr;
    for (const auto& held : list->data) {
        auto* e = held.get();
        const auto* setting = e && e->effect ? e->effect->effectSetting : nullptr;
        if (!setting) continue;
        for (const auto& p : kPowers)
            if (setting->GetFormID() == p.effect) {
                spell = p.spell;
                return e;
            }
    }
    return nullptr;
}

// Whether the effects of spell `spell` are running on `actor` (it mutated).
bool hasEffectOf(RE::Actor* actor, std::uint32_t spell) {
    auto* list = actor->GetActiveEffectList();
    if (!list || !spell) return false;
    for (const auto& held : list->data) {
        const auto* e = held.get();
        if (e && e->spell && e->spell->GetFormID() == spell) return true;
    }
    return false;
}

float healthPart(RE::Actor* actor) {
    auto* avs = RE::ActorValue::GetSingleton();
    if (!avs || !avs->health) return 1.f;
    const float full = actor->GetPermanentActorValue(*avs->health);
    return full > 0.f ? actor->GetActorValue(*avs->health) / full : 1.f;
}

void say(RE::Actor* actor) {
    const auto text = std::format("{} has mutated!", nameOf(actor));
    RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true);
}

void tell(std::uint32_t ref, std::uint32_t spell) {
    std::scoped_lock lock(g_mtx);
    if (g_out.size() < 64) g_out.push_back({ref, spell});
    ++g_sent;
}

void hostLook(std::uint32_t id, RE::Actor* actor, Seen& s, clock::time_point now) {
    if (s.told) return;
    std::uint32_t spell = 0;
    auto* ability = abilityOf(actor, spell);
    if (!ability) return;  // AbLegendaryExplode-only records and the like: nothing mutates
    const auto flag = effectScriptBool(ability, kScript, "PoweredUp");
    const bool powered = flag.value_or(false) || hasEffectOf(actor, spell);
    if (powered) {
        s.told = true;
        tell(id, spell);
        LOG_I(Sync, "legendary: {:08X} ({}) mutated in our game (power-up {:08X}; the script's flag {}); the guests are told", id,
              nameOf(actor), spell, flag ? (*flag ? "is set" : "is not set yet") : "can't be read");
        return;
    }
    // A guest's hit took it under half: the script never hears of that (no hit in our game).
    const bool dead = actor->lifeState == 1 || actor->lifeState == 2;
    if (dead || s.guestHitAt == clock::time_point{} || now - s.guestHitAt > std::chrono::seconds(3)) return;
    const float part = healthPart(actor);
    if (part >= kThreshold || part <= 0.f) return;
    s.guestHitAt = {};
    if (!setEffectScriptBool(ability, kScript, "PoweredUp", true)) {
        if (g_logs < 100) {
            ++g_logs;
            LOG_W(Sync, "legendary: {:08X} ({}) is at {:.0f}% after a guest's hit, but its script's flag can't be set; it will "
                        "mutate at the next hit in our own game instead",
                  id, nameOf(actor), part * 100.f);
        }
        return;
    }
    const bool cast = scriptApplySpell(actor, spell, actor);
    s.told = true;
    ++g_byGuestHit;
    tell(id, spell);
    say(actor);
    LOG_I(Sync, "legendary: {:08X} ({}) is at {:.0f}% after a guest's hit: it mutates (the script only hears hits in our own "
                "game, so we cast its power-up {:08X}: {}); everyone is told",
          id, nameOf(actor), part * 100.f, spell, cast ? "call sent" : "call REFUSED");
}

void guestLook(std::uint32_t id, RE::Actor* actor, Seen& s) {
    std::uint32_t spell = 0;
    auto* ability = abilityOf(actor, spell);
    // Its own script must not fire: only the host's enemy mutates.
    if (g_hold && ability && !s.held) {
        const auto before = effectScriptBool(ability, kScript, "PoweredUp");
        const bool ok = setEffectScriptBool(ability, kScript, "PoweredUp", true);
        s.held = ok;
        if (ok) ++g_heldCount;
        else if (!s.holdLogged) ++g_holdFailed;
        if (!s.holdLogged && g_logs < 200) {
            ++g_logs;
            s.holdLogged = true;
            if (ok)
                LOG_I(Sync, "legendary: our copy {:08X} ({}) will not mutate on its own (its script's flag was {}, now set); it "
                            "mutates when the host's does",
                      id, nameOf(actor), before ? (*before ? "set already: it HAD mutated here" : "not set") : "unreadable");
            else
                LOG_W(Sync, "legendary: our copy {:08X} ({}): its script's flag can't be set yet (no script bound to the "
                            "ability's effect); it may mutate on its own",
                      id, nameOf(actor));
        }
    }
    if (s.told) return;
    const auto hostRef = npcs::hostIdOf(id, false);
    const auto it = hostRef ? g_mutated.find(hostRef) : g_mutated.end();
    if (it == g_mutated.end()) return;
    s.told = true;
    ++g_shown;
    const std::uint32_t power = it->second ? it->second : spell;
    const bool dead = actor->lifeState == 1 || actor->lifeState == 2;
    const bool already = power && hasEffectOf(actor, power);
    bool cast = false;
    if (!dead && power && !already) cast = scriptApplySpell(actor, power, actor);
    if (!dead) say(actor);
    LOG_I(Sync, "legendary: the host's {:08X} mutated; our copy {:08X} ({}) {}", hostRef, id, nameOf(actor),
          dead ? "is dead already, nothing shown"
               : already ? "had the power-up on it already"
                         : cast ? "gets the same power-up (call sent)" : "could not be given the power-up (call REFUSED or unknown)");
}

void look(clock::time_point now) {
    for (const auto& r : objects::nearbyActors(kRangeMeters)) {
        auto* actor = r->As<RE::Actor>();
        if (!actor || !legendaryNpc(actor->GetNPC())) continue;
        const auto id = actor->GetFormID();
        auto& s = g_seen[id];
        s.lastSeen = now;
        if (!s.metLogged) {
            s.metLogged = true;
            ++g_met;
            if (g_logs < 200) {
                ++g_logs;
                std::uint32_t spell = 0;
                const bool ability = abilityOf(actor, spell) != nullptr;
                LOG_I(Sync, "legendary: {:08X} ({}) is a legendary enemy (record {:08X}; {})", id, nameOf(actor),
                      actor->GetNPC() ? actor->GetNPC()->GetFormID() : 0u,
                      ability ? std::format("it can mutate, power-up {:08X}", spell) : std::string("no mutation ability running on it"));
            }
        }
        if (g_weHost) hostLook(id, actor, s, now);
        else guestLook(id, actor, s);
    }
    if (g_seen.size() > 1000)
        std::erase_if(g_seen, [&](const auto& kv) { return now - kv.second.lastSeen > std::chrono::minutes(5); });
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncLegendary;
    g_hold = s.legendaryHold;
}

void install() {
    if (g_installed.exchange(true)) return;
    auto* keyword = RE::TESForm::GetFormByID(kEncTypeLegendary);
    LOG_I(Sync, "legendary: {} (sync_legendary = {}, legendary_hold = {}); the game's legendary keyword {:08X} {}",
          g_on.load() ? "the host's legendary enemies and their mutations are everyone's" : "every game rolls its own", g_on.load(),
          g_hold.load(), kEncTypeLegendary, keyword && keyword->Is(RE::ENUM_FORM_ID::kKYWD) ? "is there" : "is NOT in this game");
}

void setHost(bool host) { g_weHost = host; }

bool isLegendaryRecord(std::uint32_t npcForm) {
    auto* form = RE::TESForm::GetFormByID(npcForm);
    return legendaryNpc(form ? form->As<RE::TESNPC>() : nullptr);
}

bool isLegendary(RE::Actor* actor) { return actor && legendaryNpc(actor->GetNPC()); }

bool shouldSwap(std::uint32_t ours, std::uint32_t hosts) {
    if (!g_on || !ours || !hosts || ours == hosts) return false;
    return isLegendaryRecord(ours) != isLegendaryRecord(hosts);
}

void guestHit(std::uint32_t ref) {
    if (!g_on || !g_active) return;
    auto* form = RE::TESForm::GetFormByID(ref);
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    if (!isLegendary(actor)) return;
    g_seen[ref].guestHitAt = clock::now();
}

std::vector<Mutation> take() {
    g_active = true;
    std::vector<Mutation> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_out);
    return out;
}

void apply(const Mutation& m) {
    if (!g_on || !m.actor) return;
    ++g_heard;
    if (g_mutated.size() > 5000) g_mutated.clear();
    g_mutated[m.actor] = m.spell;
}

void onFrame() {
    if (!g_on || !g_active || !g_installed) return;
    const auto now = clock::now();
    if (load_watch::loading()) {
        g_seen.clear();
        return;
    }
    if (now - g_lookAt >= std::chrono::milliseconds(300)) {
        g_lookAt = now;
        look(now);
    }
    if (now - g_debugAt >= std::chrono::seconds(1)) {
        g_debugAt = now;
        auto line = g_weHost ? std::format("legendary: host; {} legendary enemies met, {} mutations told ({} of them set off by a "
                                           "guest's hit)",
                                           g_met, g_sent, g_byGuestHit)
                             : std::format("legendary: guest; {} legendary copies met, {} kept from mutating on their own ({} could "
                                           "not be), {} mutations heard, {} shown",
                                           g_met, g_heldCount, g_holdFailed, g_heard, g_shown);
        std::scoped_lock lock(g_mtx);
        g_debug = {std::move(line)};
    }
}

void clear() {
    g_active = false;
    g_seen.clear();
    g_mutated.clear();
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::legendary
