#include "npcs.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "anim_drive.h"
#include "anim_spy.h"
#include "main_thread.h"
#include "puppets.h"
#include "wp/interpolation.h"

namespace wp::plugin::npcs {
namespace {

using clock = std::chrono::steady_clock;

constexpr float kUnitsPerMeter = 70.f;

// INI
std::atomic<bool> g_on{true};
std::atomic<int>  g_every{2};
std::atomic<float>       g_range{45.f * kUnitsPerMeter};
std::atomic<std::size_t> g_max{24};
std::atomic<bool> g_place{true};    // npc_place: 0 = only watch and log, touch nothing
std::atomic<bool> g_hold{true};     // npc_hold = events: our own game's events are refused
std::atomic<bool> g_events{true};   // npc_events: the host's events are replayed
std::atomic<bool> g_anim{true};     // anim_sync
std::atomic<int>  g_stateEvery{5};  // seconds between state lines per actor
std::atomic<bool> g_health{true};   // npc_health: guests show the host's health on their copies
std::atomic<bool> g_deaths{true};   // npc_deaths: an actor dead on the host dies on guests
std::atomic<bool> g_damage{true};   // npc_damage: a guest's own hits are sent to the host
std::atomic<bool> g_playerDamage{true};  // player_damage

std::mutex       g_hitMtx;
std::vector<Hit> g_hits;  // under g_hitMtx
std::mutex                   g_varsMtx;
std::vector<anim_drive::Var> g_vars;  // the animation values to copy, in the session's order (under g_varsMtx)

std::mutex               g_debugMtx;
std::vector<std::string> g_debug;  // under g_debugMtx

void publishDebug(std::vector<std::string> lines) {
    std::scoped_lock lock(g_debugMtx);
    g_debug = std::move(lines);
}

// Life states of the game (ACTOR_LIFE_STATE): 1 dying, 2 dead; 7 an essential actor that
// is down, 8 bleeding out.
bool isDead(const RE::Actor* a) { return a->lifeState == 1 || a->lifeState == 2; }
bool isDown(const RE::Actor* a) { return a->lifeState == 7 || a->lifeState == 8; }

RE::Actor* loadedActor(std::uint32_t refForm, const char** why = nullptr) {
    auto* form = RE::TESForm::GetFormByID(refForm);
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    const char* reason = nullptr;
    if (!form) reason = "no such reference in our game";
    else if (!actor) reason = "that id is not an actor in our game";
    else if (actor->IsDisabled()) reason = "it is disabled in our game";
    else if (!actor->parentCell || !actor->Get3D()) reason = "it is not loaded in our game (other area, or too far)";
    if (why) *why = reason;
    return reason ? nullptr : actor;
}

std::string nameOf(RE::Actor* actor) {
    const auto* npc = actor ? actor->GetNPC() : nullptr;
    if (!npc) return "?";
    const auto name = RE::TESFullName::GetFullName(*npc);
    return name.empty() ? std::format("unnamed, record {:08X}", npc->GetFormID())
                        : std::format("{}, record {:08X}", name, npc->GetFormID());
}

float healthOf(RE::Actor* actor) {
    if (auto* avs = RE::ActorValue::GetSingleton(); avs && avs->health) {
        const float maxHp = actor->GetPermanentActorValue(*avs->health);
        if (maxHp > 0.f) return std::clamp(actor->GetActorValue(*avs->health) / maxHp, 0.f, 1.f);
    }
    return 1.f;
}

float distance(const Vec3& a, const RE::NiPoint3& b) {
    const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
    return std::sqrt(dx * dx + dy * dy + dz * dz);
}

// ---------------------------------------------------------------------------------------
// Host

struct Sent {
    Vec3              pos, vel;
    clock::time_point at{};
    clock::time_point lastSent{};
    std::string       name;
    bool              deadLogged = false;
};
std::unordered_map<std::uint32_t, Sent> g_sent;  // by reference id
clock::time_point g_hostSummaryAt{};
int               g_hostRuntime = 0, g_hostFar = 0;

void sampleGraph(RE::Actor* actor, const std::vector<anim_drive::Var>& vars, ActorState& s) {
    s.animCount = static_cast<std::uint8_t>((std::min)(vars.size(), static_cast<std::size_t>(kMaxAnimFloats)));
    for (std::size_t i = 0; i < s.animCount; ++i) {
        float v = 0.f;
        if (vars[i].isInt) {
            std::int32_t n = 0;
            if (actor->GetGraphVariableImplInt(vars[i].name, n)) v = static_cast<float>(n);
            s.animStepped |= std::uint64_t{1} << i;
        } else {
            actor->GetGraphVariableImplFloat(vars[i].name, v);
        }
        s.anim[i] = v;
    }
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncNpcs;
    g_every = std::clamp(s.npcEvery, 1, 15);
    g_range = std::clamp(s.npcRangeMeters, 5.f, 150.f) * kUnitsPerMeter;
    g_max = static_cast<std::size_t>(std::clamp(s.npcMax, 1, 30));
    g_place = s.npcPlace;
    g_hold = s.npcHold != "none";
    g_events = s.npcEvents;
    g_anim = s.animSync;
    g_health = s.npcHealth;
    g_deaths = s.npcDeaths;
    g_damage = s.npcDamage;
    g_playerDamage = s.playerDamage;
    g_stateEvery = (std::max)(1, s.standinStateEvery);
    {
        std::vector<anim_drive::Var> vars;
        for (const auto& n : s.animFloats)
            if (vars.size() < static_cast<std::size_t>(kMaxAnimFloats)) vars.push_back(anim_drive::parseVar(n));
        std::scoped_lock lock(g_varsMtx);
        g_vars = std::move(vars);
    }
    static bool framed = false;
    if (!framed) {
        framed = true;
        main_thread::everyFrame([] { frame(); });
        LOG_I(Sync, "npcs: sync_npcs {}, range {:.0f} m, at most {}, read every {} ticks, npc_place {}, npc_hold {}, "
                    "npc_events {}",
              s.syncNpcs, g_range.load() / kUnitsPerMeter, g_max.load(), g_every.load(), g_place.load(),
              g_hold.load() ? "events" : "none", g_events.load());
    }
}

bool enabled() { return g_on.load(std::memory_order_relaxed); }
int  every() { return g_every.load(std::memory_order_relaxed); }

std::vector<Sample> sampleHost(Tick tick) {
    std::vector<Sample> out;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!enabled() || !player || !player->parentCell) return out;
    const auto here = player->GetPosition();
    const auto now = clock::now();
    std::vector<anim_drive::Var> vars;
    if (g_anim) {
        std::scoped_lock lock(g_varsMtx);
        vars = g_vars;
    }

    struct Candidate {
        RE::Actor*    actor;
        std::uint32_t id;
        float         score;  // distance, a little shorter for actors already being sent
    };
    std::vector<Candidate> found;
    int runtime = 0, tooFar = 0;
    for (const auto id : anim_drive::liveActors(1500)) {
        auto* actor = loadedActor(id);
        if (!actor || actor == player || anim_drive::standInBaseOf(actor)) continue;
        const auto p = actor->GetPosition();
        const float d = distance({here.x, here.y, here.z}, p);
        if (d > g_range.load()) {
            ++tooFar;
            continue;
        }
        // Created while playing: this id means another actor, or nothing, on a guest's PC.
        if (id >= 0xFF000000u) {
            ++runtime;
            continue;
        }
        found.push_back({actor, id, g_sent.count(id) ? d * 0.8f : d});
    }
    std::sort(found.begin(), found.end(), [](const Candidate& a, const Candidate& b) { return a.score < b.score; });
    const std::size_t limit = g_max.load();
    const float range = g_range.load();
    const std::size_t over = found.size() > limit ? found.size() - limit : 0;
    if (over) found.resize(limit);
    g_hostRuntime = runtime;
    g_hostFar = tooFar;

    std::string added, dropped;
    std::unordered_set<std::uint32_t> ids;
    for (const auto& c : found) {
        ids.insert(c.id);
        auto* actor = c.actor;
        const bool isNew = !g_sent.count(c.id);
        auto& sent = g_sent[c.id];
        const auto p = actor->GetPosition();
        Sample smp;
        smp.refForm = c.id;
        if (const auto* npc = actor->GetNPC()) smp.baseForm = npc->GetFormID();
        auto& s = smp.state;
        s.tick = tick;
        s.pos = {p.x, p.y, p.z};
        s.yaw = actor->data.angle.z;
        if (isNew) {
            sent.name = nameOf(actor);
            added += std::format(" {:08X} ({})", c.id, sent.name);
        } else {
            const float dt = std::chrono::duration<float>(now - sent.at).count();
            const Vec3 step = s.pos - sent.pos;
            const float moved = std::sqrt(step.x * step.x + step.y * step.y + step.z * step.z);
            if (moved > SnapshotBuffer::kSnapDistance) {
                s.flags |= ActorFlags::kTeleported;
                sent.vel = {};
            } else if (dt >= 0.025f && dt < 0.5f) {
                sent.vel = step * (1.f / dt);
            } else if (dt >= 0.5f) {
                sent.vel = {};
            }
            if (dt < 0.025f) {  // two reads in one frame: nothing new to say
                sent.lastSent = now;
                continue;
            }
        }
        s.vel = sent.vel;
        sent.pos = s.pos;
        sent.at = now;
        sent.lastSent = now;
        const float speed = std::sqrt(s.vel.x * s.vel.x + s.vel.y * s.vel.y);
        s.locomotion = speed < 15.f ? 0 : speed < 160.f ? 1 : speed < 420.f ? 2 : 3;
        if (actor->IsSneaking()) s.flags |= ActorFlags::kSneaking;
        if (actor->GetWeaponMagicDrawn()) s.flags |= ActorFlags::kWeaponDrawn;
        if (isDead(actor)) s.flags |= ActorFlags::kDead;
        if (isDown(actor)) s.flags |= ActorFlags::kDowned;
        s.health = (s.flags & ActorFlags::kDead) ? 0.f : healthOf(actor);
        if (g_anim) sampleGraph(actor, vars, s);
        if ((s.flags & ActorFlags::kDead) && !sent.deadLogged) {
            sent.deadLogged = true;
            LOG_I(Sync, "npcs: {:08X} ({}) is dead in our game", c.id, sent.name);
        }
        LOG_T(Sync, "npc {:08X} tick {} pos ({:.0f}, {:.0f}, {:.0f}) yaw {:.2f} speed {:.0f} flags {:02X} hp {:.2f}",
              c.id, tick, s.pos.x, s.pos.y, s.pos.z, s.yaw, speed, s.flags, s.health);
        out.push_back(std::move(smp));
    }
    for (auto it = g_sent.begin(); it != g_sent.end();) {
        if (!ids.count(it->first) && now - it->second.lastSent > std::chrono::seconds(2)) {
            dropped += std::format(" {:08X} ({})", it->first, it->second.name);
            it = g_sent.erase(it);
        } else {
            ++it;
        }
    }
    if (!added.empty() || !dropped.empty()) {
        std::vector<std::uint32_t> tapped;
        tapped.reserve(g_sent.size());
        for (const auto& [id, sent] : g_sent) tapped.push_back(id);
        anim_drive::setTapped(tapped);
        LOG_I(Sync, "npcs: sending {} of the host's actors to guests now{}{}{}{}", g_sent.size(),
              added.empty() ? "" : "; new:", added, dropped.empty() ? "" : "; no longer near:", dropped);
    }
    if (now - g_hostSummaryAt > std::chrono::seconds(10)) {
        g_hostSummaryAt = now;
        auto line = std::format("npcs (host): sending {} actors within {:.0f} m", g_sent.size(), range / kUnitsPerMeter);
        if (over) line += std::format("; {} more are near but over the limit of {}", over, limit);
        if (runtime)
            line += std::format("; {} actors created while playing (FF ids) are near and NOT sent yet", runtime);
        LOG_D(Sync, "{}", line);
        publishDebug({line});
    }
    return out;
}

void stopHost() {
    if (g_sent.empty()) return;
    LOG_I(Sync, "npcs: no longer sending the host's actors ({} were being sent)", g_sent.size());
    g_sent.clear();
    anim_drive::setTapped({});
    publishDebug({});
}

// ---------------------------------------------------------------------------------------
// Guest

namespace {

struct Mirror {
    std::uint32_t     refForm = 0, baseForm = 0;
    std::string       name;
    ActorState        target;
    clock::time_point targetAt{};
    bool              haveTarget = false;
    bool              seen = false;          // in the host's list this round
    bool              met = false;           // our copy was found at least once
    RE::Actor*        driven = nullptr;      // handed to anim_drive (kept to release it)
    const char*       missingWhy = nullptr;  // last reason our copy could not be used
    bool              hostDead = false, deadLogged = false, ownDeadLogged = false;
    int               killTries = 0;
    clock::time_point killAt{};
    bool              ownDeathReported = false;
    bool              haveHealth = false;
    float             lastSetHealth = 1.f;   // our copy's health fraction after our last look at it
    float             ownPending = 0.f;      // our own hits the host has not answered yet (fraction)
    clock::time_point ownPendingAt{};
    int               hitsSent = 0, hitLogs = 0, ignoredLogs = 0, healthWrites = 0;
    int               weaponTicks = 0, weaponTries = 0;
    int               events = 0, eventsTaken = 0, eventLogs = 0;
    float             firstGap = 0.f;        // how far our copy was when we first took it over, meters
    float             worstGap = 0.f;        // worst distance found before a placement since the last state line
    clock::time_point stateAt{};
};
std::unordered_map<NetId, Mirror> g_mirrors;
clock::time_point g_guestSummaryAt{};

clock::time_point g_ownAttackAt{};  // when our own character was last seen attacking

// Our own character is firing or swinging: a health loss on a copy right now is ours.
// Six seconds cover a grenade's fuse and a burning or bleeding target.
void noteOwnAttack(clock::time_point now) {
    const auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return;
    if (static_cast<unsigned>(player->gunState) == 8u || static_cast<unsigned>(player->meleeAttackState) != 0u)
        g_ownAttackAt = now;
}
bool ownAttackRecent(clock::time_point now) {
    return g_ownAttackAt != clock::time_point{} && now - g_ownAttackAt < std::chrono::seconds(6);
}

void queueHit(NetId target, float fraction) {
    std::scoped_lock lock(g_hitMtx);
    if (g_hits.size() < 256) g_hits.push_back({target, fraction});
}

// The host's health on our copy, and our own damage on the way to the host.
void syncHealth(RE::Actor* actor, Mirror& m, NetId id, float hostHealth, clock::time_point now) {
    auto* avs = RE::ActorValue::GetSingleton();
    if (!avs || !avs->health) return;
    const float maxHp = actor->GetPermanentActorValue(*avs->health);
    if (maxHp <= 0.f) return;
    const float cur = actor->GetActorValue(*avs->health) / maxHp;
    if (m.haveHealth) {
        const float drop = m.lastSetHealth - cur;
        if (drop > 0.004f) {
            if (g_damage && ownAttackRecent(now)) {
                queueHit(id, drop);
                m.ownPending += drop;
                m.ownPendingAt = now;
                ++m.hitsSent;
                if (m.hitLogs++ < 20)
                    LOG_D(Sync, "npc {:08X} ({}): lost {:.0f} health ({:.1f}% of {:.0f}) to us; sent to the host", m.refForm,
                          m.name, drop * maxHp, drop * 100.f, maxHp);
            } else if (m.ignoredLogs++ < 6) {
                LOG_D(Sync, "npc {:08X} ({}): lost {:.0f} health in our game while we were not attacking; not sent "
                            "(the host's game decides)",
                      m.refForm, m.name, drop * maxHp);
            }
        }
    }
    if (m.ownPending > 0.f && now - m.ownPendingAt > std::chrono::milliseconds(700)) m.ownPending = 0.f;
    const float target = std::clamp(hostHealth - m.ownPending, 0.01f, 1.f);
    const float diff = target - cur;
    if (std::abs(diff) > 0.012f) {
        if (diff > 0.f) actor->RestoreActorValue(*avs->health, diff * maxHp);
        else actor->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, *avs->health, diff * maxHp);
        const float after = actor->GetActorValue(*avs->health) / maxHp;
        if (m.healthWrites++ < 8)
            LOG_D(Sync, "npc {:08X} ({}): health {:.0f}% in our game, {:.0f}% on the host: set, now {:.0f}%", m.refForm,
                  m.name, cur * 100.f, hostHealth * 100.f, after * 100.f);
        m.lastSetHealth = after;
    } else {
        m.lastSetHealth = cur;
    }
    m.haveHealth = true;
}

void letGo(Mirror& m) {
    if (!m.driven) return;
    anim_drive::setMirror(m.driven, false);
    anim_drive::release(m.driven);
    m.driven = nullptr;
}

}  // namespace

void apply(const std::vector<View>& views) {
    if (!enabled()) {
        if (!g_mirrors.empty()) clear();
        return;
    }
    const auto now = clock::now();
    noteOwnAttack(now);
    for (auto& [id, m] : g_mirrors) m.seen = false;
    for (const auto& v : views) {
        auto& m = g_mirrors[v.id];
        const bool isNew = m.refForm == 0;
        m.refForm = v.refForm;
        m.baseForm = v.baseForm;
        m.seen = true;
        const auto& s = v.state;
        m.hostDead = (s.flags & ActorFlags::kDead) != 0;

        const char* why = nullptr;
        auto* actor = loadedActor(v.refForm, &why);
        if (!actor) {
            if (isNew || m.missingWhy != why)
                LOG_I(Sync, "npc {:08X} (net id {}): the host has it at ({:.0f}, {:.0f}, {:.0f}), but {}", v.refForm, v.id,
                      s.pos.x, s.pos.y, s.pos.z, why);
            m.missingWhy = why;
            m.haveTarget = false;
            letGo(m);
            continue;
        }
        const auto own = actor->GetPosition();
        const float gap = distance(s.pos, own) / kUnitsPerMeter;
        if (!m.met || m.missingWhy) {
            m.name = nameOf(actor);
            const auto* npc = actor->GetNPC();
            const std::uint32_t ownBase = npc ? npc->GetFormID() : 0;
            // Records made while playing (FF ids: a leveled actor's own copy) differ per PC by design.
            const bool baseDiffers = v.baseForm && ownBase && v.baseForm != ownBase && v.baseForm < 0xFF000000u &&
                                     ownBase < 0xFF000000u;
            LOG_I(Sync, "npc {:08X} ({}): taking it over from our own game; ours stood {:.1f} m from where the host "
                        "has it, ours {}, the host's {}{}",
                  v.refForm, m.name, gap, isDead(actor) ? "DEAD" : "alive", m.hostDead ? "DEAD" : "alive",
                  baseDiffers ? std::format("; DIFFERENT RECORD: the host's is {:08X}", v.baseForm) : std::string());
            if (!m.met) m.firstGap = gap;
            m.met = true;
            m.missingWhy = nullptr;
        }
        m.worstGap = (std::max)(m.worstGap, gap);
        m.target = s;
        m.targetAt = now;
        m.haveTarget = true;

        const bool ownDead = isDead(actor);
        if (!ownDead && !m.hostDead && g_health) syncHealth(actor, m, v.id, s.health, now);
        if (m.hostDead && !ownDead) {
            // Dead on the host: it dies here too.
            if (!g_deaths) {
                if (!m.deadLogged)
                    LOG_W(Sync, "npc {:08X} ({}): dead on the host, alive in our game (npc_deaths = 0)", v.refForm, m.name);
                m.deadLogged = true;
            } else if (m.killTries < 3 && now >= m.killAt) {
                ++m.killTries;
                m.killAt = now + std::chrono::seconds(2);
                const bool sent = scriptKill(actor);
                LOG_I(Sync, "npc {:08X} ({}): dead on the host; killing our copy (try {}): {}", v.refForm, m.name,
                      m.killTries, sent ? "call sent" : "call REFUSED");
            } else if (m.killTries >= 3 && now >= m.killAt && !m.deadLogged) {
                m.deadLogged = true;
                LOG_W(Sync, "npc {:08X} ({}): dead on the host, but our copy is still alive after 3 tries", v.refForm,
                      m.name);
            }
        } else if (ownDead && !m.hostDead && !m.ownDeadLogged) {
            // It died in our game first. If that was our doing, the host has to hear the rest
            // of the damage; otherwise the host's game is right and ours is out of step.
            m.ownDeadLogged = true;
            if (g_damage && ownAttackRecent(now) && !m.ownDeathReported) {
                m.ownDeathReported = true;
                queueHit(v.id, (m.haveHealth ? m.lastSetHealth : 1.f) + 0.05f);
                LOG_I(Sync, "npc {:08X} ({}): we killed it in our game; the rest of its health sent to the host as our hit",
                      v.refForm, m.name);
            } else {
                LOG_W(Sync, "npc {:08X} ({}): DEAD in our game, alive on the host, and not by our own attack", v.refForm,
                      m.name);
            }
        }
        // A body on the ground is left where it fell on each PC.
        if (!g_place || m.hostDead || ownDead) {
            letGo(m);
            continue;
        }

        if (g_anim) {
            anim_drive::drive(actor, s);
            m.driven = actor;
            anim_drive::setMirror(actor, g_hold.load());
            const bool wantDrawn = (s.flags & ActorFlags::kWeaponDrawn) != 0;
            anim_drive::setWeaponWant(actor, wantDrawn);
            if (actor->GetWeaponMagicDrawn() == wantDrawn) {
                m.weaponTicks = 0;
                m.weaponTries = 0;
            } else if (++m.weaponTicks >= 10 && m.weaponTries < 3) {
                m.weaponTicks = 0;
                ++m.weaponTries;
                anim_spy::Origin origin("the host's npc weapon");
                actor->DrawWeaponMagicHands(wantDrawn);
                LOG_D(Sync, "npc {:08X} ({}): the host's has its weapon {}, ours not: {} (try {})", v.refForm, m.name,
                      wantDrawn ? "out" : "away", wantDrawn ? "drawing" : "putting away", m.weaponTries);
            }
        }

        if (now - m.stateAt > std::chrono::seconds(g_stateEvery.load())) {
            m.stateAt = now;
            const float speed = std::hypot(s.vel.x, s.vel.y);
            LOG_D(Sync, "npc {:08X} ({}) state: host at ({:.0f}, {:.0f}, {:.0f}) heading {:.2f} speed {:.0f} flags {:02X} "
                        "hp {:.2f}; our copy was up to {:.1f} m off before placement; events from the host {} ({} taken); "
                        "ours: {}; animation: {}",
                  v.refForm, m.name, s.pos.x, s.pos.y, s.pos.z, s.yaw, speed, s.flags, s.health, m.worstGap, m.events,
                  m.eventsTaken, anim_spy::actorState(actor), m.driven ? anim_drive::describe(actor) : "not driven");
            m.worstGap = 0.f;
        }
    }
    for (auto it = g_mirrors.begin(); it != g_mirrors.end();) {
        if (it->second.seen) {
            ++it;
            continue;
        }
        auto& m = it->second;
        letGo(m);
        if (m.met)
            LOG_I(Sync, "npc {:08X} ({}): the host stopped sending it; back to our own game ({} events replayed)",
                  m.refForm, m.name, m.events);
        it = g_mirrors.erase(it);
    }

    if (now - g_guestSummaryAt > std::chrono::seconds(10)) {
        g_guestSummaryAt = now;
        int shown = 0, missing = 0, dead = 0;
        for (const auto& [id, m] : g_mirrors) {
            if (!m.haveTarget) ++missing;
            else if (m.hostDead) ++dead;
            else ++shown;
        }
        std::vector<std::string> lines;
        if (!g_mirrors.empty()) {
            lines.push_back(std::format("npcs (guest): the host sends {} actors; {} follow the host here, {} are not "
                                        "loaded in our game, {} are dead on the host",
                                        g_mirrors.size(), shown, missing, dead));
            LOG_D(Sync, "{}", lines.back());
        }
        publishDebug(std::move(lines));
    }
}

void frame() {
    if (g_mirrors.empty() || !g_place) return;
    const auto now = clock::now();
    for (auto& [id, m] : g_mirrors) {
        if (!m.haveTarget || m.hostDead) continue;
        auto* actor = loadedActor(m.refForm);
        if (!actor || isDead(actor)) continue;
        const float dt = (std::min)(std::chrono::duration<float>(now - m.targetAt).count(), 0.15f);
        const auto& s = m.target;
        actor->SetPosition(RE::NiPoint3(s.pos.x + s.vel.x * dt, s.pos.y + s.vel.y * dt, s.pos.z + s.vel.z * dt), true);
        actor->SetHeading(s.yaw);
    }
}

void playEvent(NetId id, const std::string& name) {
    const auto it = g_mirrors.find(id);
    if (it == g_mirrors.end() || name.empty()) return;
    auto& m = it->second;
    ++m.events;
    if (!g_events || !g_place || !m.haveTarget || m.hostDead) return;
    auto* actor = loadedActor(m.refForm);
    if (!actor || isDead(actor)) return;
    bool taken = false;
    {
        anim_spy::Origin origin("the host's npc event");
        taken = actor->NotifyAnimationGraphImpl(RE::BSFixedString(name.c_str()));
    }
    if (taken) ++m.eventsTaken;
    if (m.eventLogs < 40) {
        ++m.eventLogs;
        LOG_D(Sync, "npc {:08X} ({}): the host's '{}' replayed: {}", m.refForm, m.name, name, taken ? "taken" : "NOT taken");
    } else {
        LOG_T(Sync, "npc {:08X}: the host's '{}' replayed: {}", m.refForm, name, taken ? "taken" : "NOT taken");
    }
}

std::vector<Hit> takeHits() {
    std::scoped_lock lock(g_hitMtx);
    return std::exchange(g_hits, {});
}

void applyHit(std::uint32_t refForm, float fraction, const std::string& by) {
    static int logs = 0;
    auto* actor = loadedActor(refForm);
    auto* avs = RE::ActorValue::GetSingleton();
    if (!actor || !avs || !avs->health || !(fraction > 0.f)) return;
    if (isDead(actor)) return;  // already dead here: nothing to add
    const float maxHp = actor->GetPermanentActorValue(*avs->health);
    if (maxHp <= 0.f) return;
    const float points = (std::min)(fraction, 1.2f) * maxHp;
    const float before = actor->GetActorValue(*avs->health);
    actor->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, *avs->health, -points);
    const float after = actor->GetActorValue(*avs->health);
    const bool kill = after <= 0.f && !isDead(actor);
    const bool sent = kill ? scriptKill(actor) : false;
    if (logs < 200 || kill) {
        ++logs;
        LOG_D(Sync, "npcs: {:08X} ({}) hit by {} for {:.0f} ({:.1f}% of {:.0f}): health {:.0f} -> {:.0f}{}", refForm,
              nameOf(actor), by, points, fraction * 100.f, maxHp, before, after,
              kill ? (sent ? "; it dies (call sent)" : "; it should die but the call was REFUSED") : "");
    }
}

void hurtPlayer(float points) {
    static int logs = 0;
    static float total = 0.f;
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* avs = RE::ActorValue::GetSingleton();
    if (!player || !player->parentCell || !avs || !avs->health || !(points > 0.f)) return;
    if (!g_playerDamage) {
        if (logs++ < 5) LOG_D(Sync, "damage: the host sent {:.0f} damage for us; not applied (player_damage = 0)", points);
        return;
    }
    const float before = player->GetActorValue(*avs->health);
    player->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, *avs->health, -(std::min)(points, 5000.f));
    const float after = player->GetActorValue(*avs->health);
    total += points;
    if (logs++ < 60)
        LOG_D(Sync, "damage: we took {:.0f} worked out on the host: health {:.0f} -> {:.0f} ({:.0f} taken this way so far)",
              points, before, after, total);
}

void clear() {
    {
        std::scoped_lock lock(g_hitMtx);
        g_hits.clear();
    }
    if (!g_mirrors.empty())
        LOG_I(Sync, "npcs: giving {} of the host's actors back to our own game", g_mirrors.size());
    for (auto& [id, m] : g_mirrors) letGo(m);
    g_mirrors.clear();
    publishDebug({});
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_debugMtx);
    return g_debug;
}

}  // namespace wp::plugin::npcs
