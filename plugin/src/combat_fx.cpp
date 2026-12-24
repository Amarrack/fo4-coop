#include "combat_fx.h"
#include "diag.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <map>
#include <mutex>
#include <set>
#include <span>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "anim_spy.h"
#include "coop_service.h"
#include "crash_log.h"
#include "load_watch.h"
#include "npcs.h"
#include "objects.h"
#include "party_hits.h"
#include "party_life.h"
#include "puppets.h"

namespace wp::plugin::combat_fx {
namespace {

using clock = std::chrono::steady_clock;

// Fallout4.esm.
constexpr std::array<std::uint32_t, 4> kBloodyMess = {0x0004A0BB, 0x001D2453, 0x001D2454, 0x001F418E};  // ranks 1-4
constexpr std::uint32_t kIdiotSavant = 0x001D2460;           // rank 3: the one whose bonus shows
constexpr std::uint32_t kIdiotSavantBoost = 0x001F6B03;      // PerkIdiotSavantXPBoostEffect
constexpr std::array<std::uint32_t, 3> kStrangerPerks = {0x0004C929, 0x001D2493, 0x001D2494};
constexpr std::uint32_t kStrangerNpc = 0x00188AA7;           // MysteriousStrangerActor

constexpr float kUnitsPerMeter = 70.f;
constexpr float kLookMeters = 40.f;         // how far around us the Stranger is looked for
constexpr float kMeleeMeters = 5.f;         // actors this near are watched for what our swing puts on them
constexpr float kBlastShowMeters = 8.f;     // around a weapon hit's explosion its damage is for show
constexpr auto  kWatchFor = std::chrono::milliseconds(1500);
constexpr auto  kBlastGap = std::chrono::milliseconds(110);  // between two explosions told (an automatic explosive gun)
constexpr int   kMessMinParts = 3;          // parts off one body at once that make a Bloody Mess

std::atomic<bool>  g_stagger{true}, g_knock{true}, g_perkFx{true}, g_weaponFx{true}, g_hostFx{true}, g_defuse{true};
std::atomic<float> g_knockSeconds{8.f};
std::atomic<bool>  g_installed{false}, g_active{false}, g_weHost{false};
std::atomic<bool>  g_canShader{false}, g_canPerks{false};

// From the hooks, any thread.
std::atomic<int> g_staggerEvents{0};
struct Impact {
    std::uint32_t projectile = 0, weapon = 0, explosion = 0, collidee = 0;
    float         point[3] = {};
};
std::mutex               g_mtx;  // g_impacts, g_out, g_debug
std::vector<Impact>      g_impacts;
std::vector<CombatFx>    g_out;
std::vector<std::string> g_debug;

// Game thread only.
struct Watch {
    clock::time_point            until{};
    std::set<std::uint32_t>      running;  // spells and enchantments of ours we told about that still run on it
};
std::unordered_map<std::uint32_t, Watch> g_watch;  // by OUR reference id
struct Mess {
    clock::time_point first{};
    std::uint32_t     hostRef = 0;
    int               parts = 0;
    bool              told = false;
};
std::unordered_map<std::uint32_t, Mess> g_mess;    // by OUR reference id
std::set<std::uint32_t> g_strangers;               // Strangers of ours already told (our reference ids)
struct Burst {
    clock::time_point at{};
    std::uint32_t     hostRef = 0;
    PlayerId          player = kNoPlayer;
    int               tries = 0;
};
std::vector<Burst> g_bursts;                       // others' Bloody Mess, waiting for the body to be dead here
std::map<PlayerId, clock::time_point> g_lying;     // other players knocked off their feet: when we stand them up anyway
clock::time_point g_lookAt{}, g_watchAt{}, g_blastAt{}, g_debugAt{}, g_downAt{}, g_showBlastAt{};
bool              g_wasDown = false;
bool              g_boostWas = false;
std::uint32_t     g_ownHandle = 0;
std::uint64_t     g_staggersTold = 0, g_staggersShown = 0, g_staggersRefused = 0, g_knocksTold = 0, g_knocksShown = 0, g_perksTold = 0,
                  g_perksShown = 0, g_blastsTold = 0, g_blastsShown = 0, g_effectsTold = 0, g_shadersShown = 0, g_spellsCast = 0,
                  g_dropped = 0;
int               g_logs = 0;

bool logNow() {
    if (g_logs >= 500) return false;
    ++g_logs;
    return true;
}

std::string nameOf(std::uint32_t form) {
    auto* f = RE::TESForm::GetFormByID(form);
    const auto name = f ? RE::TESFullName::GetFullName(*f) : std::string_view{};
    return name.empty() ? std::format("{:08X}", form) : std::format("{:08X} '{}'", form, name);
}

std::string actorName(RE::Actor* actor) {
    const auto* npc = actor ? actor->GetNPC() : nullptr;
    const auto name = npc ? RE::TESFullName::GetFullName(*npc) : std::string_view{};
    return name.empty() ? "unnamed" : std::string(name);
}

RE::Actor* actorOf(std::uint32_t ourRef) {
    auto* form = ourRef ? RE::TESForm::GetFormByID(ourRef) : nullptr;
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    return actor && !actor->IsDeleted() && !actor->IsDisabled() && actor->Get3D() ? actor : nullptr;
}

bool isDead(const RE::Actor* a) { return a->lifeState == 1 || a->lifeState == 2; }

RE::Actor* bodyOf(PlayerId id) {
    for (const auto& [owner, actor] : Puppets::get().bodies())
        if (owner == id) return actor;
    return nullptr;
}

std::uint32_t rawHandle(RE::TESObjectREFR* ref) {
    const auto h = ref->GetHandle();
    std::uint32_t raw = 0;
    static_assert(sizeof(h) == sizeof(raw));
    std::memcpy(&raw, static_cast<const void*>(&h), sizeof(raw));
    return raw;
}

bool holdsAny(RE::PlayerCharacter* player, std::span<const std::uint32_t> perks) {
    if (!g_canPerks) return false;
    for (const auto id : perks) {
        auto* form = RE::TESForm::GetFormByID(id);
        auto* perk = form ? form->As<RE::BGSPerk>() : nullptr;
        if (perk && player->GetPerkRank(perk) > 0) return true;
    }
    return false;
}

void tell(CombatFx fx) {
    std::scoped_lock lock(g_mtx);
    if (g_out.size() < 128) g_out.push_back(std::move(fx));
    else ++g_dropped;
}

void say(const std::string& text) {
    CoopService::get().addChatLine("* " + text);
    RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true);
}

// ---- Our own character ----

void readStagger(RE::PlayerCharacter* player) {
    const int events = g_staggerEvents.exchange(0);
    if (events <= 0 || !g_stagger) return;
    float dir = 0.f, strength = 0.5f;
    static const RE::BSFixedString kDir{"staggerDirection"}, kStrength{"staggerMagnitude"};
    const bool haveDir = player->GetGraphVariableImplFloat(kDir, dir);
    const bool haveStrength = player->GetGraphVariableImplFloat(kStrength, strength);
    if (!std::isfinite(dir)) dir = 0.f;
    if (!std::isfinite(strength)) strength = 0.5f;
    CombatFx fx;
    fx.kind = CombatFxKind::Stagger;
    fx.dir.x = std::clamp(dir, 0.f, 1.f);
    fx.amount = std::clamp(strength, 0.f, 1.f);
    tell(fx);
    ++g_staggersTold;
    if (logNow())
        LOG_I(Sync, "combat fx: our character was staggered (direction {:.2f}{}, strength {:.2f}{}); the others are told", fx.dir.x,
              haveDir ? "" : " (not readable, a guess)", fx.amount, haveStrength ? "" : " (not readable, a guess)");
}

void readKnock(RE::PlayerCharacter* player, clock::time_point now) {
    if (!g_knock) return;
    const auto state = static_cast<std::uint32_t>(player->knockState);
    const bool down = state != static_cast<std::uint32_t>(RE::KNOCK_STATE_ENUM::kNormal) &&
                      state != static_cast<std::uint32_t>(RE::KNOCK_STATE_ENUM::kGetUp) && !party_life::isDown();
    if (down && !g_wasDown) {
        g_wasDown = true;
        g_downAt = now;
        CombatFx fx;
        fx.kind = CombatFxKind::Knockdown;
        const auto p = player->GetPosition();
        fx.pos = {p.x, p.y, p.z};
        // Thrown backwards, as far as we know: away from where it looks.
        const float yaw = player->data.angle.z;
        fx.dir = {-std::sin(yaw), -std::cos(yaw), 0.f};
        fx.amount = 1.f;
        tell(fx);
        ++g_knocksTold;
        if (logNow()) LOG_I(Sync, "combat fx: our character was knocked off its feet (knock state {}); the others are told", state);
    } else if (!down && g_wasDown) {
        g_wasDown = false;
        CombatFx fx;
        fx.kind = CombatFxKind::GetUp;
        tell(fx);
        if (logNow())
            LOG_I(Sync, "combat fx: our character is getting up after {:.1f} s (knock state {}); the others are told",
                  std::chrono::duration<float>(now - g_downAt).count(), state);
    }
}

// Does an effect of the Idiot Savant bonus run on our character?
bool boostRuns(RE::PlayerCharacter* player) {
    auto* list = player->GetActiveEffectList();
    if (!list) return false;
    constexpr auto kGone = static_cast<std::uint32_t>(RE::ActiveEffect::Flags::kInactive) |
                           static_cast<std::uint32_t>(RE::ActiveEffect::Flags::kDispelled);
    for (const auto& held : list->data) {
        const auto* e = held.get();
        if (!e || !e->effect || !e->effect->effectSetting || (static_cast<std::uint32_t>(e->flags.underlying()) & kGone)) continue;
        if (e->effect->effectSetting->GetFormID() == kIdiotSavantBoost) return true;
    }
    return false;
}

bool isStranger(RE::Actor* actor) {
    const auto* npc = actor ? actor->GetNPC() : nullptr;
    return npc && npc->GetFormID() == kStrangerNpc;
}

// The spells and enchantments of ours that run on `actor` right now.
std::set<std::uint32_t> oursOn(RE::Actor* actor) {
    std::set<std::uint32_t> out;
    auto* list = actor->GetActiveEffectList();
    if (!list) return out;
    constexpr auto kGone = static_cast<std::uint32_t>(RE::ActiveEffect::Flags::kInactive) |
                           static_cast<std::uint32_t>(RE::ActiveEffect::Flags::kDispelled);
    for (const auto& held : list->data) {
        const auto* e = held.get();
        if (!e || !e->spell || (static_cast<std::uint32_t>(e->flags.underlying()) & kGone)) continue;
        std::uint32_t caster = 0;
        std::memcpy(&caster, static_cast<const void*>(&e->caster), sizeof(caster));
        if (!caster || caster != g_ownHandle) continue;
        const auto id = e->spell->GetFormID();
        if (id >= 0xFF000000u) continue;
        if (e->spell->Is(RE::ENUM_FORM_ID::kENCH) || e->spell->Is(RE::ENUM_FORM_ID::kSPEL)) out.insert(id);
    }
    return out;
}

void watchTargets(clock::time_point now) {
    for (auto it = g_watch.begin(); it != g_watch.end();) {
        auto& w = it->second;
        auto* actor = actorOf(it->first);
        if (!actor || (now >= w.until && w.running.empty())) {
            it = g_watch.erase(it);
            continue;
        }
        const auto ours = oursOn(actor);
        // What has worn off may be told again when it is put on anew.
        std::erase_if(w.running, [&](std::uint32_t id) { return !ours.count(id); });
        if (now < w.until) {
            CombatFx fx;
            fx.kind = CombatFxKind::WeaponHit;
            for (const auto id : ours) {
                if (w.running.count(id) || fx.extra.size() >= kMaxCombatFxExtra) continue;
                w.running.insert(id);
                fx.extra.push_back(id);
            }
            if (!fx.extra.empty()) {
                fx.target = npcs::hostIdOf(it->first, g_weHost);
                const auto p = actor->GetPosition();
                fx.pos = {p.x, p.y, p.z};
                std::string what;
                for (const auto id : fx.extra) what += (what.empty() ? "" : ", ") + nameOf(id);
                if (fx.target) {
                    tell(fx);
                    ++g_effectsTold;
                }
                if (logNow())
                    LOG_I(Sync, "combat fx: our hit put {} on {:08X} ({}){}", what, it->first, actorName(actor),
                          fx.target ? std::format("; the others are told (host's id {:08X})", fx.target)
                                    : std::string("; the host doesn't have this actor, so nobody is told"));
            }
        }
        ++it;
    }
}

void takeImpacts(clock::time_point now) {
    std::vector<Impact> impacts;
    {
        std::scoped_lock lock(g_mtx);
        impacts.swap(g_impacts);
    }
    if (!g_weaponFx) return;
    for (const auto& i : impacts) {
        auto* hit = i.collidee && !party_hits::isPartyId(i.collidee) ? actorOf(i.collidee) : nullptr;
        if (hit && !isDead(hit) && g_watch.size() < 64) g_watch[i.collidee].until = now + kWatchFor;
        if (!i.explosion || now - g_blastAt < kBlastGap) continue;
        g_blastAt = now;
        CombatFx fx;
        fx.kind = CombatFxKind::WeaponHit;
        fx.form = i.explosion;
        fx.pos = {i.point[0], i.point[1], i.point[2]};
        fx.target = hit ? npcs::hostIdOf(i.collidee, g_weHost) : 0;
        tell(fx);
        ++g_blastsTold;
        if (g_blastsTold <= 40 && logNow())
            LOG_I(Sync, "combat fx: our shot ({} from {}) went off as {} at ({:.0f}, {:.0f}, {:.0f}); the others are told",
                  nameOf(i.projectile), nameOf(i.weapon), nameOf(i.explosion), fx.pos.x, fx.pos.y, fx.pos.z);
    }
}

// Twice a second: who stands within reach of a swing, and whether the Stranger is here.
void lookAround(RE::PlayerCharacter* player, clock::time_point now) {
    const bool strangerPerk = g_perkFx && holdsAny(player, kStrangerPerks);
    const auto here = player->GetPosition();
    for (const auto& r : objects::nearbyActors(strangerPerk ? kLookMeters : kMeleeMeters)) {
        auto* actor = r ? r->As<RE::Actor>() : nullptr;
        if (!actor || isDead(actor)) continue;
        const auto id = actor->GetFormID();
        const auto p = actor->GetPosition();
        const float meters = std::sqrt((p.x - here.x) * (p.x - here.x) + (p.y - here.y) * (p.y - here.y) + (p.z - here.z) * (p.z - here.z)) /
                             kUnitsPerMeter;
        if (g_weaponFx && meters <= kMeleeMeters && g_watch.size() < 64) {
            auto& w = g_watch[id];
            w.until = std::max(w.until, now + std::chrono::milliseconds(800));
        }
        if (strangerPerk && isStranger(actor) && g_strangers.insert(id).second) {
            CombatFx fx;
            fx.kind = CombatFxKind::Perk;
            fx.form = kStrangerPerks[0];
            fx.pos = {p.x, p.y, p.z};
            tell(fx);
            ++g_perksTold;
            LOG_I(Sync, "combat fx: the Mysterious Stranger ({:08X}) turned up for our character {:.0f} m away; the others are told", id,
                  meters);
        }
    }
    if (g_strangers.size() > 200) g_strangers.clear();
    // Idiot Savant, rank 3: its bonus just started.
    if (g_perkFx) {
        const bool boost = boostRuns(player);
        if (boost && !g_boostWas) {
            CombatFx fx;
            fx.kind = CombatFxKind::Perk;
            fx.form = kIdiotSavant;
            tell(fx);
            ++g_perksTold;
            LOG_I(Sync, "combat fx: our character's Idiot Savant bonus started; the others are told");
        }
        g_boostWas = boost;
    }
}

// Bodies that lost parts in our game: three or more at once with the perk is a Bloody Mess.
void judgeMess(RE::PlayerCharacter* player, clock::time_point now) {
    for (auto it = g_mess.begin(); it != g_mess.end();) {
        auto& m = it->second;
        if (!m.told && m.parts >= kMessMinParts && g_perkFx && holdsAny(player, kBloodyMess)) {
            m.told = true;
            CombatFx fx;
            fx.kind = CombatFxKind::Perk;
            fx.form = kBloodyMess[0];
            fx.target = m.hostRef;
            if (auto* actor = actorOf(it->first)) {
                const auto p = actor->GetPosition();
                fx.pos = {p.x, p.y, p.z};
            }
            tell(fx);
            ++g_perksTold;
            if (logNow())
                LOG_I(Sync, "combat fx: {:08X} lost {} parts at once and our character holds Bloody Mess; the others are told to burst "
                            "their copy (host's id {:08X})",
                      it->first, m.parts, m.hostRef);
        }
        if (now - m.first > std::chrono::seconds(4)) it = g_mess.erase(it);
        else ++it;
    }
}

// ---- The others ----

void showStagger(const CombatFx& fx) {
    auto* body = bodyOf(fx.player);
    if (!body) return;
    static const RE::BSFixedString kDir{"staggerDirection"}, kStrength{"staggerMagnitude"}, kStart{"staggerStart"};
    body->SetGraphVariableFloat(kDir, std::clamp(fx.dir.x, 0.f, 1.f));
    body->SetGraphVariableFloat(kStrength, std::clamp(fx.amount, 0.f, 1.f));
    bool taken = false;
    {
        anim_spy::Origin origin("its player was staggered");
        taken = body->NotifyAnimationGraphImpl(kStart);
    }
    if (taken) ++g_staggersShown;
    else ++g_staggersRefused;
    if (logNow())
        LOG_I(Sync, "combat fx: player {} was staggered (direction {:.2f}, strength {:.2f}); its stand-in {}", static_cast<int>(fx.player),
              fx.dir.x, fx.amount, taken ? "staggers too" : "did NOT take the stagger");
}

void showKnock(const CombatFx& fx, clock::time_point now) {
    auto* body = bodyOf(fx.player);
    if (fx.kind == CombatFxKind::GetUp) {
        const auto it = g_lying.find(fx.player);
        if (it == g_lying.end()) return;
        // A moment for the game to stand it up where it lies, then it is placed again.
        it->second = std::min(it->second, now + std::chrono::milliseconds(1500));
        Puppets::get().letFall(fx.player, 1.5f);
        if (logNow()) LOG_I(Sync, "combat fx: player {} is getting up; its stand-in is placed again in a moment", static_cast<int>(fx.player));
        return;
    }
    if (!body) return;
    const float seconds = std::clamp(g_knockSeconds.load(), 1.f, 30.f);
    Puppets::get().letFall(fx.player, seconds);
    g_lying[fx.player] = now + std::chrono::milliseconds(static_cast<int>(seconds * 1000.f));
    // The game's own push, from where it stands: it goes limp and drops on the spot.
    const bool sent = scriptPushAway(body, body, std::clamp(fx.amount, 0.f, 5.f));
    ++g_knocksShown;
    if (logNow())
        LOG_I(Sync, "combat fx: player {} was knocked off its feet; its stand-in is let fall for up to {:.0f} s: {}",
              static_cast<int>(fx.player), seconds, sent ? "push sent" : "push REFUSED");
}

void showPerk(const CombatFx& fx, const std::string& name, clock::time_point now) {
    ++g_perksShown;
    if (std::find(kBloodyMess.begin(), kBloodyMess.end(), fx.form) != kBloodyMess.end()) {
        if (fx.target && g_bursts.size() < 32) g_bursts.push_back({now + std::chrono::milliseconds(300), fx.target, fx.player, 0});
        return;
    }
    if (fx.form == kIdiotSavant) {
        say(std::format("{}'s Idiot Savant kicked in", name));
    } else if (std::find(kStrangerPerks.begin(), kStrangerPerks.end(), fx.form) != kStrangerPerks.end()) {
        say(std::format("The Mysterious Stranger turned up for {}", name));
    } else {
        if (logNow()) LOG_I(Sync, "combat fx: player {}'s perk {} went off; nothing is shown for that perk", static_cast<int>(fx.player), nameOf(fx.form));
        return;
    }
    LOG_I(Sync, "combat fx: player {} ({}): perk {} went off; said on screen", static_cast<int>(fx.player), name, nameOf(fx.form));
}

// Others' Bloody Mess: the body must be dead here first (the kill comes from the host).
void burstBodies(clock::time_point now) {
    for (auto it = g_bursts.begin(); it != g_bursts.end();) {
        if (now < it->at) {
            ++it;
            continue;
        }
        auto* actor = actorOf(npcs::ourIdOf(it->hostRef, g_weHost));
        if (actor && isDead(actor)) {
            const bool sent = scriptBloodyMess(actor, "Torso");
            if (logNow())
                LOG_I(Sync, "combat fx: player {}'s Bloody Mess: our copy {:08X} ({}) of the body bursts: {}", static_cast<int>(it->player),
                      actor->GetFormID(), actorName(actor), sent ? "call sent" : "call REFUSED");
            it = g_bursts.erase(it);
        } else if (++it->tries >= 12) {
            if (logNow())
                LOG_I(Sync, "combat fx: player {}'s Bloody Mess on the host's {:08X}: {} after 6 s; left as it is", static_cast<int>(it->player),
                      it->hostRef, actor ? "our copy is still alive" : "we have no copy of it in our world");
            it = g_bursts.erase(it);
        } else {
            it->at = now + std::chrono::milliseconds(500);
            ++it;
        }
    }
}

// Does casting it take health off its target?
bool doesDamage(const RE::MagicItem* item) {
    auto* avs = RE::ActorValue::GetSingleton();
    for (const auto* e : item->listOfEffects) {
        const auto* setting = e ? e->effectSetting : nullptr;
        if (!setting) continue;
        const auto archetype = static_cast<std::int32_t>(setting->data.archetype.underlying());
        const bool changesValue = archetype == static_cast<std::int32_t>(RE::EffectArchetypes::ArchetypeID::kValueModifier) ||
                                  archetype == static_cast<std::int32_t>(RE::EffectArchetypes::ArchetypeID::kDualValueModifier) ||
                                  archetype == static_cast<std::int32_t>(RE::EffectArchetypes::ArchetypeID::kPeakValueModifier);
        if (changesValue && avs && setting->data.primaryAV == avs->health) return true;
    }
    return false;
}

void showHit(const CombatFx& fx, clock::time_point now) {
    // What went off where.
    if (fx.form) {
        auto* form = RE::TESForm::GetFormByID(fx.form);
        if (form && form->Is(RE::ENUM_FORM_ID::kEXPL)) {
            if (now - g_showBlastAt >= std::chrono::milliseconds(60)) {
                g_showBlastAt = now;
                party_hits::noteShowBlast(fx.pos.x, fx.pos.y, fx.pos.z, kBlastShowMeters);
                const auto blast = placeObjectAt(fx.form, RE::NiPoint3(fx.pos.x, fx.pos.y, fx.pos.z), RE::NiPoint3());
                ++g_blastsShown;
                if (g_blastsShown <= 40 && logNow())
                    LOG_I(Sync, "combat fx: player {}'s shot went off as {} at ({:.0f}, {:.0f}, {:.0f}); the same explosion is set off "
                                "here for show: {}",
                          static_cast<int>(fx.player), nameOf(fx.form), fx.pos.x, fx.pos.y, fx.pos.z,
                          blast ? std::format("made by the engine as {:08X}", blast) : std::string("the engine made NOTHING"));
            }
        } else if (logNow()) {
            LOG_W(Sync, "combat fx: player {}'s shot went off as {:08X}, which is not an explosion in our game; not shown",
                  static_cast<int>(fx.player), fx.form);
        }
    }
    if (fx.extra.empty() || !fx.target) return;
    auto* actor = actorOf(npcs::ourIdOf(fx.target, g_weHost));
    if (!actor) {
        if (logNow())
            LOG_I(Sync, "combat fx: player {}'s hit put {} effects on the host's {:08X}; we have no copy of it in our world",
                  static_cast<int>(fx.player), fx.extra.size(), fx.target);
        return;
    }
    for (const auto id : fx.extra) {
        auto* form = RE::TESForm::GetFormByID(id);
        const RE::MagicItem* item = nullptr;
        if (form && form->Is(RE::ENUM_FORM_ID::kENCH)) item = form->As<RE::EnchantmentItem>();
        else if (form && form->Is(RE::ENUM_FORM_ID::kSPEL)) item = form->As<RE::SpellItem>();
        if (!item) {
            if (logNow()) LOG_W(Sync, "combat fx: player {}'s hit put {:08X} on {:08X}, which is no spell or enchantment in our game", static_cast<int>(fx.player), id, actor->GetFormID());
            continue;
        }
        // The host's game decides what its enemies do: an effect that takes no health (frozen,
        // paralysed, slowed) is cast there for real. Damage is the shooter's word already.
        if (g_weHost && g_hostFx && form->Is(RE::ENUM_FORM_ID::kSPEL) && !doesDamage(item) && !isDead(actor)) {
            auto* caster = bodyOf(fx.player);
            const bool sent = scriptApplySpell(caster ? caster : actor, id, actor);
            ++g_spellsCast;
            if (logNow())
                LOG_I(Sync, "combat fx: player {}'s hit put {} on {:08X} ({}); it does no damage, so our game (the host) casts it for "
                            "real: {}",
                      static_cast<int>(fx.player), nameOf(id), actor->GetFormID(), actorName(actor), sent ? "call sent" : "call REFUSED");
            continue;
        }
        int shaders = 0;
        if (g_canShader) {
            for (const auto* e : item->listOfEffects) {
                const auto* setting = e ? e->effectSetting : nullptr;
                auto* shader = setting ? setting->data.effectShader : nullptr;
                if (!shader) continue;
                const float seconds = std::clamp(static_cast<float>(e->data.duration), 1.5f, 15.f);
                actor->ApplyEffectShader(shader, seconds);
                ++shaders;
                ++g_shadersShown;
            }
        }
        if (logNow())
            LOG_I(Sync, "combat fx: player {}'s hit put {} on {:08X} ({}); shown here with {} of its hit shaders{}", static_cast<int>(fx.player),
                  nameOf(id), actor->GetFormID(), actorName(actor), shaders, g_canShader ? "" : " (the shader call is NOT known in this game)");
    }
}

void refreshDebug() {
    std::vector<std::string> lines;
    lines.push_back(std::format("combat fx: stagger {}, knockdown {}, perks {}, weapon hits {} (host casts {}, stand-in blasts defused {}); "
                                "watching {} actors, {} players lying",
                                g_stagger.load(), g_knock.load(), g_perkFx.load(), g_weaponFx.load(), g_hostFx.load(), g_defuse.load(),
                                g_watch.size(), g_lying.size()));
    lines.push_back(std::format("combat fx: told: staggers {}, knockdowns {}, perks {}, explosions {}, effects {} (dropped {}); shown: "
                                "staggers {} (refused {}), knockdowns {}, perks {}, explosions {}, shaders {}, spells cast {}",
                                g_staggersTold, g_knocksTold, g_perksTold, g_blastsTold, g_effectsTold, g_dropped, g_staggersShown,
                                g_staggersRefused, g_knocksShown, g_perksShown, g_blastsShown, g_shadersShown, g_spellsCast));
    std::scoped_lock lock(g_mtx);
    g_debug = std::move(lines);
}

}  // namespace

void configure(const Settings& s) {
    g_stagger = s.syncStagger;
    g_knock = s.syncKnockdown;
    g_knockSeconds = s.knockdownSeconds;
    g_perkFx = s.syncPerkFx;
    g_weaponFx = s.syncWeaponFx;
    g_hostFx = s.weaponFxHost;
    g_defuse = s.syncWeaponFx && s.standinBlastDefuse;
}

void install() {
    if (g_installed.exchange(true)) return;
    g_canShader = crash_log::knowsId(RE::ID::TESObjectREFR::ApplyEffectShader.id());
    g_canPerks = crash_log::knowsId(RE::ID::Actor::GetPerkRank.id());
    const auto have = [](std::uint32_t id, RE::ENUM_FORM_ID type) {
        auto* form = RE::TESForm::GetFormByID(id);
        return form && form->Is(type);
    };
    LOG_I(Sync, "combat fx: stagger {} (sync_stagger), knockdown {} (sync_knockdown, up to {:.0f} s), perks {} (sync_perk_fx; Bloody "
                "Mess {}, Idiot Savant {}, Mysterious Stranger {} and his actor {} in this game; perks can{} be read), weapon hits {} "
                "(sync_weapon_fx; hit shaders can{} be shown; the host casts harmless effects: {}; stand-ins' explosive shots lose "
                "their explosion: {})",
          g_stagger.load() ? "shared" : "not shared", g_knock.load() ? "shared" : "not shared", g_knockSeconds.load(),
          g_perkFx.load() ? "shared" : "not shared", have(kBloodyMess[0], RE::ENUM_FORM_ID::kPERK) ? "found" : "NOT found",
          have(kIdiotSavant, RE::ENUM_FORM_ID::kPERK) ? "found" : "NOT found", have(kStrangerPerks[0], RE::ENUM_FORM_ID::kPERK) ? "found" : "NOT found",
          have(kStrangerNpc, RE::ENUM_FORM_ID::kNPC_) ? "found" : "NOT found", g_canPerks.load() ? "" : " NOT",
          g_weaponFx.load() ? "shared" : "not shared", g_canShader.load() ? "" : " NOT", g_hostFx.load(), g_defuse.load());
}

void setHost(bool host) { g_weHost = host; }

bool takesStagger() { return g_active.load(std::memory_order_relaxed) && g_stagger.load(std::memory_order_relaxed); }
void ownStaggerEvent() { g_staggerEvents.fetch_add(1, std::memory_order_relaxed); }

void ownImpact(std::uint32_t projectile, std::uint32_t weapon, std::uint32_t explosion, std::uint32_t collidee, const float point[3]) {
    if (!g_active.load(std::memory_order_relaxed) || !g_weaponFx.load(std::memory_order_relaxed)) return;
    if (!explosion && !collidee) return;  // an ordinary bullet in a wall
    std::scoped_lock lock(g_mtx);
    if (g_impacts.size() >= 64) return;
    Impact i{projectile, weapon, explosion, collidee, {point[0], point[1], point[2]}};
    g_impacts.push_back(i);
}

bool defuseStandInBlasts() { return g_active.load(std::memory_order_relaxed) && g_defuse.load(std::memory_order_relaxed); }

void ownLimbOff(std::uint32_t hostRef, std::uint32_t ourRef) {
    if (!g_active || !g_perkFx || !hostRef) return;
    auto& m = g_mess[ourRef];
    if (m.parts == 0) m.first = clock::now();
    m.hostRef = hostRef;
    ++m.parts;
}

bool keepLocal(RE::Actor* actor) { return g_perkFx.load(std::memory_order_relaxed) && isStranger(actor); }

std::vector<CombatFx> take() {
    g_active = true;
    std::scoped_lock lock(g_mtx);
    return std::exchange(g_out, {});
}

void apply(const CombatFx& fx, const std::string& name) {
    if (fx.player == kNoPlayer || !g_installed) return;
    const auto now = clock::now();
    switch (fx.kind) {
    case CombatFxKind::Stagger:
        if (g_stagger) showStagger(fx);
        break;
    case CombatFxKind::Knockdown:
    case CombatFxKind::GetUp:
        if (g_knock) showKnock(fx, now);
        break;
    case CombatFxKind::Perk:
        if (g_perkFx) showPerk(fx, name, now);
        break;
    case CombatFxKind::WeaponHit:
        if (g_weaponFx) showHit(fx, now);
        break;
    }
}

void onFrame() {
    if (!g_installed || !g_active) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell || load_watch::loading()) return;
    const auto now = clock::now();
    g_ownHandle = rawHandle(player);

    readStagger(player);
    readKnock(player, now);
    takeImpacts(now);
    if (now - g_watchAt >= std::chrono::milliseconds(100)) {
        g_watchAt = now;
        if (g_weaponFx) watchTargets(now);
        judgeMess(player, now);
        burstBodies(now);
        // A stand-in whose player never said it got up is stood up anyway.
        for (auto it = g_lying.begin(); it != g_lying.end();) {
            if (now >= it->second) it = g_lying.erase(it);
            else ++it;
        }
    }
    if (now - g_lookAt >= std::chrono::milliseconds(500)) {
        g_lookAt = now;
        if (g_weaponFx || g_perkFx) lookAround(player, now);
    }
    if (now - g_debugAt >= std::chrono::milliseconds(500)) {
        g_debugAt = now;
        refreshDebug();
    }
}

void clear() {
    g_active = false;
    g_watch.clear();
    g_mess.clear();
    g_strangers.clear();
    g_bursts.clear();
    g_lying.clear();
    g_wasDown = false;
    g_boostWas = false;
    g_staggerEvents = 0;
    std::scoped_lock lock(g_mtx);
    g_impacts.clear();
    g_out.clear();
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::combat_fx
