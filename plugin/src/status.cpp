#include "status.h"
#include "diag.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

#include "crash_log.h"
#include "load_watch.h"
#include "puppets.h"

namespace wp::plugin::status {
namespace {

using clock = std::chrono::steady_clock;

// The survival illnesses (Fallout4.esm, ALCH HC_DiseaseEffect_...): insomnia, lethargy,
// fatigue, parasites, weakness, infection.
constexpr std::uint32_t kIllnessFirst = 0x0000088B, kIllnessLast = 0x00000890;

// The perks that matter to other games (Fallout4.esm), every rank a record of its own.
constexpr std::array<std::uint32_t, 30> kPerks = {
    0x0004A0AB, 0x0004A0AE, 0x0004A0AF, 0x00065E5D, 0x00065E5E,  // Toughness 1-5
    0x000CA99D, 0x000CA99E, 0x000CA99F, 0x00065E4B, 0x00065E4C,  // Refractor 1-5
    0x001D2479, 0x001D247A, 0x001D247B,                          // Rad Resistant 1-3
    0x0004C92D, 0x00024AFD, 0x00024AFE,                          // Adamantium Skeleton 1-3
    0x0004DDEE, 0x001D2492, 0x001E0791,                          // Moving Target 1-3
    0x001D247F, 0x001D2480, 0x001D2482,                          // Rooted 1-3
    0x001D247C, 0x001D247D, 0x001D247E,                          // Ricochet 1-3
    0x0004C935, 0x000B9882, 0x000B9883, 0x000B9884, 0x000B9881,  // Sneak 1-5
};

struct Limb {
    std::uint8_t bit;
    const char*  tag;   // on the nameplate
    const char*  name;  // in the log
};
constexpr std::array<Limb, 6> kLimbs = {{
    {kLimbHead, "HEAD", "head"},
    {kLimbTorso, "TORSO", "torso"},
    {kLimbLeftArm, "L.ARM", "left arm"},
    {kLimbRightArm, "R.ARM", "right arm"},
    {kLimbLeftLeg, "L.LEG", "left leg"},
    {kLimbRightLeg, "R.LEG", "right leg"},
}};

std::atomic<bool> g_on{true}, g_plate{true}, g_limbs{true}, g_perks{true};
std::atomic<bool> g_installed{false}, g_active{false}, g_weHost{false};
std::atomic<bool> g_canPerks{false};

std::mutex g_mtx;  // g_own, g_ownDirty, g_plates, g_debug
PlayerStatus g_own;
bool         g_ownDirty = false;
std::map<PlayerId, Plate> g_plates;
std::vector<std::string>  g_debug;

// Game thread only.
struct Other {
    PlayerStatus status;
    RE::Actor*   body = nullptr;          // the stand-in the things below were done to
    std::uint8_t crippledGiven = 0;       // limbs we crippled on that body
    std::set<std::uint32_t> perksGiven;   // perks we gave that body
    clock::time_point lookAt{};
};
std::map<PlayerId, Other> g_others;
clock::time_point g_readAt{}, g_debugAt{};
bool              g_haveOwn = false;
std::uint64_t     g_limbsCrippled = 0, g_limbsHealed = 0, g_perksGiven = 0, g_perksTaken = 0;
int               g_logs = 0;

RE::ActorValueInfo* limbValue(std::uint8_t bit) {
    auto* avs = RE::ActorValue::GetSingleton();
    if (!avs) return nullptr;
    switch (bit) {
    case kLimbHead: return avs->perceptionCondition;
    case kLimbTorso: return avs->enduranceCondition;
    case kLimbLeftArm: return avs->leftAttackCondition;
    case kLimbRightArm: return avs->rightAttackCondition;
    case kLimbLeftLeg: return avs->leftMobiltyCondition;  // the library spells it so
    case kLimbRightLeg: return avs->rightMobilityCondition;
    default: return nullptr;
    }
}

std::string nameOf(std::uint32_t form) {
    auto* f = RE::TESForm::GetFormByID(form);
    const auto name = f ? RE::TESFullName::GetFullName(*f) : std::string_view{};
    return name.empty() ? std::format("{:08X}", form) : std::string(name);
}

std::string limbsOf(std::uint8_t crippled, bool tags) {
    std::string out;
    for (const auto& l : kLimbs)
        if (crippled & l.bit) out += (out.empty() ? "" : tags ? " " : ", ") + std::string(tags ? l.tag : l.name);
    return out;
}

std::string listOf(const std::vector<std::uint32_t>& forms) {
    if (forms.empty()) return "none";
    std::string out;
    for (const auto f : forms) out += (out.empty() ? "" : ", ") + nameOf(f);
    return out;
}

std::string describe(const PlayerStatus& s) {
    return std::format("crippled: {}; radiation {}; addictions: {}; illnesses: {}; {} perks of the shared list",
                       s.crippled ? limbsOf(s.crippled, false) : "nothing", s.rads, listOf(s.addictions), listOf(s.illnesses),
                       s.perks.size());
}

// How our own character is right now.
PlayerStatus readOwn(RE::PlayerCharacter* player) {
    PlayerStatus s;
    auto* avs = RE::ActorValue::GetSingleton();
    for (const auto& l : kLimbs)
        if (auto* av = limbValue(l.bit); av && player->GetActorValue(*av) <= 0.f) s.crippled |= l.bit;
    if (avs && avs->rads) {
        const float rads = player->GetActorValue(*avs->rads);
        if (std::isfinite(rads)) s.rads = static_cast<std::uint16_t>(std::clamp(rads, 0.f, static_cast<float>(kMaxRads)));
    }
    std::set<std::uint32_t> addictions, illnesses;
    if (auto* list = player->GetActiveEffectList()) {
        constexpr auto kGone = static_cast<std::uint32_t>(RE::ActiveEffect::Flags::kInactive) |
                               static_cast<std::uint32_t>(RE::ActiveEffect::Flags::kDispelled);
        for (const auto& held : list->data) {
            const auto* e = held.get();
            if (!e || !e->spell || (static_cast<std::uint32_t>(e->flags.underlying()) & kGone)) continue;
            const auto id = e->spell->GetFormID();
            if (id >= 0xFF000000u) continue;
            if (const auto* spell = e->spell->As<RE::SpellItem>()) {
                const auto type = static_cast<std::int32_t>(spell->data.spellType.underlying());
                if (type == static_cast<std::int32_t>(RE::MagicSystem::SpellType::kAddiction)) addictions.insert(id);
                else if (type == static_cast<std::int32_t>(RE::MagicSystem::SpellType::kDisease)) illnesses.insert(id);
            } else if (e->spell->Is(RE::ENUM_FORM_ID::kALCH) && id >= kIllnessFirst && id <= kIllnessLast) {
                illnesses.insert(id);
            }
        }
    }
    for (const auto f : addictions)
        if (s.addictions.size() < kMaxStatusForms) s.addictions.push_back(f);
    for (const auto f : illnesses)
        if (s.illnesses.size() < kMaxStatusForms) s.illnesses.push_back(f);
    if (g_perks && g_canPerks) {
        std::set<std::uint32_t> held;
        for (const auto id : kPerks) {
            auto* form = RE::TESForm::GetFormByID(id);
            auto* perk = form ? form->As<RE::BGSPerk>() : nullptr;
            if (perk && player->GetPerkRank(perk) > 0) held.insert(id);
        }
        s.perks.assign(held.begin(), held.end());
    }
    return s;
}

// What the nameplate over that player says.
Plate plateFor(const PlayerStatus& s) {
    Plate p;
    p.rads = std::clamp(static_cast<float>(s.rads) / static_cast<float>(kMaxRads), 0.f, 1.f);
    const auto add = [&p](const std::string& part) { p.line += (p.line.empty() ? "" : "  ") + part; };
    if (s.rads >= 10) add(std::format("RADS {}", static_cast<int>(s.rads)));
    if (s.crippled) add(limbsOf(s.crippled, true));
    if (s.addictions.size() == 1) add(nameOf(s.addictions[0]));
    else if (s.addictions.size() > 1) add(std::format("{} addictions", s.addictions.size()));
    if (s.illnesses.size() == 1) add(nameOf(s.illnesses[0]));
    else if (s.illnesses.size() > 1) add(std::format("{} illnesses", s.illnesses.size()));
    return p;
}

// The stand-in's limbs as its player's are.
void matchLimbs(Other& o, RE::Actor* body) {
    for (const auto& l : kLimbs) {
        auto* av = limbValue(l.bit);
        if (!av) continue;
        const bool want = (o.status.crippled & l.bit) != 0;
        const float now = body->GetActorValue(*av);
        if (want && now > 0.f) {
            body->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, *av, -(now + 1.f));
            o.crippledGiven |= l.bit;
            ++g_limbsCrippled;
            if (g_logs < 300) {
                ++g_logs;
                LOG_I(Sync, "status: player {}'s {} is crippled; its stand-in's is crippled too (its condition was {:.0f}, now {:.0f})",
                      static_cast<int>(o.status.player), l.name, now, body->GetActorValue(*av));
            }
        } else if (!want && now <= 0.f) {
            // Healed in its player's game, or crippled here by something that hit the stand-in:
            // either way its player's limb is fine, so this one is too.
            body->RestoreActorValue(*av, 10000.f);
            const bool ours = (o.crippledGiven & l.bit) != 0;
            o.crippledGiven &= static_cast<std::uint8_t>(~l.bit);
            ++g_limbsHealed;
            if (g_logs < 300) {
                ++g_logs;
                LOG_I(Sync, "status: player {}'s {} is not crippled; its stand-in's is healed ({}; its condition is now {:.0f})",
                      static_cast<int>(o.status.player), l.name,
                      ours ? "we had crippled it" : "our game had crippled it by itself", body->GetActorValue(*av));
            }
        }
    }
}

// The host's stand-in of a player holds that player's perks from the list.
void matchPerks(Other& o, RE::Actor* body) {
    if (!g_canPerks) return;
    for (const auto id : o.status.perks) {
        if (o.perksGiven.count(id)) continue;
        if (std::find(kPerks.begin(), kPerks.end(), id) == kPerks.end()) continue;  // only perks of the list
        o.perksGiven.insert(id);
        auto* form = RE::TESForm::GetFormByID(id);
        auto* perk = form ? form->As<RE::BGSPerk>() : nullptr;
        if (!perk) continue;
        body->AddPerk(perk, 1);
        ++g_perksGiven;
        if (g_logs < 300) {
            ++g_logs;
            LOG_I(Sync, "status: player {} holds the perk {} ({:08X}); its stand-in here is given it (it now has rank {})",
                  static_cast<int>(o.status.player), nameOf(id), id, static_cast<int>(body->GetPerkRank(perk)));
        }
    }
    for (auto it = o.perksGiven.begin(); it != o.perksGiven.end();) {
        if (std::find(o.status.perks.begin(), o.status.perks.end(), *it) != o.status.perks.end()) {
            ++it;
            continue;
        }
        auto* form = RE::TESForm::GetFormByID(*it);
        if (auto* perk = form ? form->As<RE::BGSPerk>() : nullptr) {
            body->RemovePerk(perk);
            ++g_perksTaken;
            if (g_logs < 300) {
                ++g_logs;
                LOG_I(Sync, "status: player {} no longer holds the perk {} ({:08X}); taken from its stand-in",
                      static_cast<int>(o.status.player), nameOf(*it), *it);
            }
        }
        it = o.perksGiven.erase(it);
    }
}

void refreshDebug() {
    std::vector<std::string> lines;
    std::string others;
    for (const auto& [id, o] : g_others)
        others += std::format(" [player {}: crippled {}, rads {}, addictions {}, illnesses {}, perks {} (given {})]", static_cast<int>(id),
                              o.status.crippled ? limbsOf(o.status.crippled, true) : "none", o.status.rads, o.status.addictions.size(),
                              o.status.illnesses.size(), o.status.perks.size(), o.perksGiven.size());
    PlayerStatus own;
    {
        std::scoped_lock lock(g_mtx);
        own = g_own;
    }
    lines.push_back(std::format("status: sync_status {}, plate {}, limbs {}, perks {} ({}); ours: {}; others:{}", g_on.load(), g_plate.load(),
                                g_limbs.load(), g_perks.load(), g_weHost.load() ? "we host: stand-ins hold them" : "the host's stand-ins hold them",
                                describe(own), others.empty() ? " none" : others));
    lines.push_back(std::format("status: stand-in limbs crippled {}, healed {}; perks given {}, taken {}", g_limbsCrippled, g_limbsHealed,
                                g_perksGiven, g_perksTaken));
    std::scoped_lock lock(g_mtx);
    g_debug = std::move(lines);
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncStatus;
    g_plate = s.syncStatus && s.statusPlate;
    g_limbs = s.syncStatus && s.statusLimbs;
    g_perks = s.syncStatus && s.statusPerks;
}

void install() {
    if (g_installed.exchange(true)) return;
    g_canPerks = crash_log::knowsId(RE::ID::Actor::GetPerkRank.id()) && crash_log::knowsId(RE::ID::Actor::AddPerk.id()) &&
                 crash_log::knowsId(RE::ID::Actor::RemovePerk.id());
    int limbs = 0, perks = 0;
    for (const auto& l : kLimbs) limbs += limbValue(l.bit) != nullptr;
    for (const auto id : kPerks) {
        auto* form = RE::TESForm::GetFormByID(id);
        perks += form && form->Is(RE::ENUM_FORM_ID::kPERK);
    }
    auto* avs = RE::ActorValue::GetSingleton();
    LOG_I(Sync, "status: {} (sync_status = {}): {} of 6 limb conditions and radiation {} in this game; nameplates {} (status_plate), "
                "stand-in limbs {} (status_limbs), stand-in perks {} (status_perks; {} of {} listed perks are perks in this game, the "
                "perk calls are{} known)",
          g_on.load() ? "shared" : "not shared", g_on.load(), limbs, avs && avs->rads ? "found" : "NOT found", g_plate.load() ? "on" : "off",
          g_limbs.load() ? "on" : "off", g_perks.load() ? "on" : "off", perks, kPerks.size(), g_canPerks.load() ? "" : " NOT");
}

void setHost(bool host) { g_weHost = host; }

std::optional<PlayerStatus> take() {
    g_active = true;
    std::scoped_lock lock(g_mtx);
    if (!g_ownDirty) return std::nullopt;
    g_ownDirty = false;
    return g_own;
}

void apply(const PlayerStatus& s) {
    if (s.player == kNoPlayer || !g_on) return;
    auto& o = g_others[s.player];
    const bool news = !(o.status == s);
    o.status = s;
    o.lookAt = {};
    if (news && g_logs < 300) {
        ++g_logs;
        LOG_I(Sync, "status: player {}: {}", static_cast<int>(s.player), describe(s));
    }
    std::scoped_lock lock(g_mtx);
    if (g_plate) g_plates[s.player] = plateFor(s);
}

void playerLeft(PlayerId id) {
    g_others.erase(id);
    std::scoped_lock lock(g_mtx);
    g_plates.erase(id);
}

void onFrame() {
    if (!g_installed || !g_active || !g_on) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || load_watch::loading()) return;
    const auto now = clock::now();

    // Our own character, twice a second.
    if (now - g_readAt >= std::chrono::milliseconds(500)) {
        g_readAt = now;
        auto s = readOwn(player);
        std::scoped_lock lock(g_mtx);
        // Radiation creeps up point by point: told in steps of five, and when it is gone.
        const bool radsNews = (s.rads == 0) != (g_own.rads == 0) || std::abs(static_cast<int>(s.rads) - static_cast<int>(g_own.rads)) >= 5;
        if (!g_haveOwn || s.crippled != g_own.crippled || radsNews || s.addictions != g_own.addictions || s.illnesses != g_own.illnesses ||
            s.perks != g_own.perks) {
            if (g_logs < 300) {
                ++g_logs;
                LOG_I(Sync, "status: our character: {}; the others are told", describe(s));
            }
            g_own = std::move(s);
            g_ownDirty = true;
            g_haveOwn = true;
        }
    }

    // The others' stand-ins, twice a second each.
    const auto bodies = Puppets::get().bodies();
    for (auto& [id, o] : g_others) {
        if (now < o.lookAt) continue;
        o.lookAt = now + std::chrono::milliseconds(500);
        RE::Actor* body = nullptr;
        for (const auto& [owner, actor] : bodies)
            if (owner == id) body = actor;
        if (body != o.body) {
            // Another body (it was placed again after a loading screen): nothing done to it yet.
            o.body = body;
            o.crippledGiven = 0;
            o.perksGiven.clear();
        }
        if (!body) continue;
        if (g_limbs) matchLimbs(o, body);
        if (g_perks && g_weHost) matchPerks(o, body);
    }

    if (now - g_debugAt >= std::chrono::milliseconds(500)) {
        g_debugAt = now;
        refreshDebug();
    }
}

void clear() {
    g_active = false;
    g_others.clear();
    g_haveOwn = false;
    std::scoped_lock lock(g_mtx);
    g_own = {};
    g_ownDirty = false;
    g_plates.clear();
}

Plate plateOf(PlayerId id) {
    std::scoped_lock lock(g_mtx);
    const auto it = g_plates.find(id);
    return it == g_plates.end() ? Plate{} : it->second;
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::status
