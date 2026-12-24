#include "shot_sync.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "crash_log.h"
#include "puppets.h"
#include "rtti_peek.h"

namespace wp::plugin::shot_sync {
namespace {

using clock = std::chrono::steady_clock;
using ms = std::chrono::milliseconds;

constexpr ms    kGrace{220};          // how long a told shot waits for the stand-in's own
constexpr ms    kVolley{90};          // told shots this close together are one pull of the trigger
constexpr ms    kLooseKeep{600};      // a stand-in's shot nobody told of yet waits this long for its telling
constexpr ms    kImpactWait{350};     // a told landing waits this long for our copy's own
constexpr ms    kPairWindow{1500};
constexpr ms    kForget{4000};
constexpr int   kMaxOwnPerSecond = 80;

std::atomic<bool> g_on{true}, g_aim{true}, g_fill{true}, g_impactFill{true};

std::mutex g_mtx;  // everything below, unless marked otherwise

// ---- our own shots ----
struct OwnShot {
    std::uint32_t ref = 0;
    Shot          shot;
};
struct OwnImpact {
    std::uint32_t     ref = 0, collidee = 0;
    Vec3              point, normal;
    clock::time_point at{};
};
struct SentShot {
    std::uint16_t     seq = 0;
    std::uint8_t      impacts = 0;
    clock::time_point at{};
};
std::vector<OwnShot>                        g_own;       // launched, not handed to the session yet
std::vector<std::uint32_t>                  g_handed;    // their refs, in the order the session got them
std::vector<OwnImpact>                      g_ownImpacts;
std::unordered_map<std::uint32_t, SentShot> g_sent;      // by our projectile's reference id
clock::time_point                           g_ownSecond{};
int                                         g_ownThisSecond = 0;

// ---- other players' shots ----
enum class State : std::uint8_t { Waiting, Paired, Filled };
struct Told {
    Shot              shot;
    clock::time_point at{};
    State             state = State::Waiting;
    std::uint32_t     localRef = 0;      // our stand-in's projectile that stands for it
    bool              localImpact = false, impactTold = false, impactDone = false;
    float             localPoint[3] = {};
    Vec3              point, normal;
    clock::time_point impactAt{};
};
struct Loose {
    std::uint32_t     handle = 0, ref = 0;
    clock::time_point at{};
    bool              impact = false;
    float             point[3] = {};
};
std::deque<Told>     g_told;
std::vector<Loose>   g_loose;
std::vector<StandIn> g_standIns;

// ---- counts (game thread unless atomic) ----
std::atomic<std::uint64_t> g_ownCount{0}, g_ownImpactCount{0}, g_aimed{0}, g_unannounced{0};
std::uint64_t g_toldCount = 0, g_paired = 0, g_filled = 0, g_fillRefused = 0, g_elsewhere = 0, g_landings = 0,
              g_landingsMatched = 0, g_landingsFilled = 0, g_soundsPlayed = 0;
double        g_landingOff = 0.0;
int           g_logs = 0;
bool          g_fireKnown = false, g_fireChecked = false;
clock::time_point g_summaryAt{};

std::mutex               g_debugMtx;
std::vector<std::string> g_debug;

NetId avatarOf(std::uint32_t handle) {  // under g_mtx
    for (const auto& s : g_standIns)
        if (s.handle == handle) return s.avatar;
    return kInvalidNetId;
}
std::uint32_t handleOf(NetId avatar) {  // under g_mtx
    for (const auto& s : g_standIns)
        if (s.avatar == avatar) return s.handle;
    return 0;
}

// The game's angles for a direction: around x is the pitch (down is positive), around z
// the heading (0 = north, clockwise).
Aim aimOf(const Vec3& d) {
    const float len = std::sqrt(d.x * d.x + d.y * d.y + d.z * d.z);
    if (!(len > 0.001f)) return {};
    return {-std::asin(std::clamp(d.z / len, -1.f, 1.f)), std::atan2(d.x, d.y)};
}
Vec3 dirOf(const float angle[3]) {
    const float cx = std::cos(angle[0]);
    return {std::sin(angle[2]) * cx, std::cos(angle[2]) * cx, -std::sin(angle[0])};
}

std::string nameOf(std::uint32_t formId) {
    if (!formId) return "none";
    auto* form = RE::TESForm::GetFormByID(formId);
    if (!form) return std::format("{:08X}", formId);
    const auto name = RE::TESFullName::GetFullName(*form);
    return name.empty() ? std::format("{:08X}", formId) : std::format("{:08X} '{}'", formId, name);
}

RE::Actor* actorOf(NetId avatar) {  // game thread
    for (const auto& s : Puppets::get().standIns())
        if (s.avatar == avatar) return s.actor;
    return nullptr;
}

// The weapon's own shot sound at the stand-in: only when the game cannot fire for it.
bool playShotSound(RE::Actor* actor, RE::TESObjectWEAP* weapon) {
    auto* audio = RE::BSAudioManager::GetSingleton();
    auto* sound = weapon ? weapon->weaponData.attackSound : nullptr;
    if (!audio || !sound || !actor) return false;
    static const bool known = crash_log::knowsId(RE::ID::BSAudioManager::GetSoundHandle.id()) &&
                              crash_log::knowsId(RE::ID::BSSoundHandle::SetPosition.id()) &&
                              crash_log::knowsId(RE::ID::BSSoundHandle::Play.id());
    if (!known) return false;
    RE::BSSoundHandle handle;
    if (!audio->GetSoundHandle(handle, static_cast<const RE::BSISoundDescriptor*>(sound), 0.f, 0x1A)) return false;
    auto pos = actor->GetPosition();
    pos.z += 100.f;
    handle.SetPosition(pos);
    return handle.Play();
}

// Fires the weapon from the stand-in, as the game's scripts do (Weapon.Fire). The
// projectile it makes is a stand-in's: the hooks pair it, turn it and take its damage off.
bool fireFor(RE::Actor* actor, const Shot& shot) {
    auto* wf = RE::TESForm::GetFormByID(shot.weapon);
    auto* weapon = wf ? wf->As<RE::TESObjectWEAP>() : nullptr;
    auto* af = shot.ammo ? RE::TESForm::GetFormByID(shot.ammo) : nullptr;
    auto* ammo = af ? af->As<RE::TESAmmo>() : nullptr;
    if (!actor || !actor->Get3D() || !weapon) return false;
    if (!g_fireChecked) {
        g_fireChecked = true;
        const auto id = RE::ID::TaskQueueInterface::QueueWeaponFire;
        g_fireKnown = crash_log::knowsId(id.id()) && rtti::inGameImage(id.address());
        if (!g_fireKnown)
            LOG_W(Sync, "shot sync: the Address Library has no 'fire this weapon' task (id {}); a shot the stand-in does not "
                        "fire itself is only heard",
                  id.id());
    }
    auto* tasks = g_fireKnown ? RE::TaskQueueInterface::GetSingleton() : nullptr;
    if (!tasks) {
        if (playShotSound(actor, weapon)) ++g_soundsPlayed;
        return false;
    }
    RE::BGSEquipIndex index;
    index.index = 0;
    tasks->QueueWeaponFire(weapon, actor, index, ammo);
    return true;
}

// The weapon's own impact effect, played from the stand-in's head towards the told point:
// the game finds the surface on that line and puts the mark, the dust and the sound there.
bool playImpact(RE::Actor* actor, const Told& t) {
    auto* wf = RE::TESForm::GetFormByID(t.shot.weapon);
    auto* weapon = wf ? wf->As<RE::TESObjectWEAP>() : nullptr;
    auto* set = weapon ? weapon->weaponData.impactDataSet : nullptr;
    if (!actor || !actor->Get3D() || !set) return false;
    auto from = actor->GetPosition();
    from.z += 120.f;  // about head height, where the "Head" node is
    const float dx = t.point.x - from.x, dy = t.point.y - from.y, dz = t.point.z - from.z;
    const float len = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (!(len > 1.f) || len > 20000.f) return false;
    return scriptPlayImpact(actor, set, "Head", dx / len, dy / len, dz / len, len + 60.f);
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncShots;
    g_aim = s.standinShotAim;
    g_fill = s.standinShotFill;
    g_impactFill = s.shotImpactFill;
}
bool enabled() { return g_on; }

void ownLaunched(std::uint32_t ref, std::uint32_t projectile, std::uint32_t weapon, std::uint32_t ammo, const float pos[3],
                 const float angle[3]) {
    if (!g_on || !ref) return;
    const auto now = clock::now();
    std::scoped_lock lock(g_mtx);
    if (now - g_ownSecond >= std::chrono::seconds(1)) {
        g_ownSecond = now;
        g_ownThisSecond = 0;
    }
    if (++g_ownThisSecond > kMaxOwnPerSecond || g_own.size() >= 256) return;
    OwnShot o;
    o.ref = ref;
    o.shot.weapon = weapon;
    o.shot.ammo = ammo;
    o.shot.projectile = projectile;
    o.shot.origin = {pos[0], pos[1], pos[2]};
    o.shot.dir = dirOf(angle);
    g_own.push_back(o);
    g_ownCount.fetch_add(1, std::memory_order_relaxed);
}

void ownImpact(std::uint32_t ref, const float point[3], const float normal[3], std::uint32_t collidee) {
    if (!g_on || !ref) return;
    std::scoped_lock lock(g_mtx);
    if (g_ownImpacts.size() >= 256) return;
    g_ownImpacts.push_back({ref, collidee, {point[0], point[1], point[2]}, {normal[0], normal[1], normal[2]}, clock::now()});
    g_ownImpactCount.fetch_add(1, std::memory_order_relaxed);
}

std::optional<Aim> standInLaunched(std::uint32_t shooterHandle, std::uint32_t ref) {
    if (!g_on || !shooterHandle || !ref) return std::nullopt;
    const auto now = clock::now();
    std::scoped_lock lock(g_mtx);
    const auto avatar = avatarOf(shooterHandle);
    if (avatar == kInvalidNetId) return std::nullopt;
    for (auto& t : g_told) {
        if (t.shot.shooter != avatar || t.localRef || now - t.at > kPairWindow) continue;
        if (t.state == State::Waiting) t.state = State::Paired;
        t.localRef = ref;
        if (!g_aim) return std::nullopt;
        g_aimed.fetch_add(1, std::memory_order_relaxed);
        return aimOf(t.shot.dir);
    }
    if (g_loose.size() < 128) g_loose.push_back({shooterHandle, ref, now});
    return std::nullopt;
}

void standInImpact(std::uint32_t ref, const float point[3]) {
    if (!g_on || !ref) return;
    std::scoped_lock lock(g_mtx);
    for (auto& t : g_told)
        if (t.localRef == ref) {
            if (!t.localImpact) {
                t.localImpact = true;
                std::copy(point, point + 3, t.localPoint);
            }
            return;
        }
    for (auto& l : g_loose)
        if (l.ref == ref && !l.impact) {
            l.impact = true;
            std::copy(point, point + 3, l.point);
            return;
        }
}

void take(NetId ownAvatar, std::vector<Shot>& shots) {
    shots.clear();
    std::scoped_lock lock(g_mtx);
    g_handed.clear();
    if (ownAvatar == kInvalidNetId) {
        g_own.clear();
        return;
    }
    for (auto& o : g_own) {
        o.shot.shooter = ownAvatar;
        shots.push_back(o.shot);
        g_handed.push_back(o.ref);
    }
    g_own.clear();
}

void sent(const std::vector<Shot>& shots) {
    const auto now = clock::now();
    std::scoped_lock lock(g_mtx);
    for (std::size_t i = 0; i < shots.size() && i < g_handed.size(); ++i)
        if (shots[i].seq) g_sent[g_handed[i]] = {shots[i].seq, 0, now};
    g_handed.clear();
    std::erase_if(g_sent, [&](const auto& e) { return now - e.second.at > std::chrono::seconds(20); });
}

std::vector<ShotImpact> takeImpacts(NetId ownAvatar) {
    std::vector<ShotImpact> out;
    const auto now = clock::now();
    std::scoped_lock lock(g_mtx);
    for (auto it = g_ownImpacts.begin(); it != g_ownImpacts.end();) {
        const auto sent = g_sent.find(it->ref);
        if (sent == g_sent.end()) {
            // Its shot is not numbered yet (it goes out on this tick or the next).
            it = now - it->at > std::chrono::seconds(2) ? g_ownImpacts.erase(it) : it + 1;
            continue;
        }
        if (ownAvatar != kInvalidNetId && sent->second.impacts < 8) {
            ShotImpact h;
            h.shooter = ownAvatar;
            h.seq = sent->second.seq;
            h.index = sent->second.impacts++;
            h.target = it->collidee;
            h.point = it->point;
            h.normal = it->normal;
            out.push_back(h);
        }
        it = g_ownImpacts.erase(it);
    }
    return out;
}

void setStandIns(const std::vector<StandIn>& standIns) {
    std::scoped_lock lock(g_mtx);
    g_standIns = standIns;
}

void apply(const std::vector<Shot>& shots, const std::vector<ShotImpact>& impacts) {
    if (!g_on) return;
    const auto now = clock::now();
    std::scoped_lock lock(g_mtx);
    for (const auto& s : shots) {
        ++g_toldCount;
        const auto handle = handleOf(s.shooter);
        if (!handle) {
            ++g_elsewhere;  // its player is not in our part of the world (or it is an NPC's)
            continue;
        }
        Told t;
        t.shot = s;
        t.at = now;
        // Did the stand-in fire already, before the telling got here?
        for (auto it = g_loose.begin(); it != g_loose.end(); ++it) {
            if (it->handle != handle || now - it->at > kLooseKeep) continue;
            t.state = State::Paired;
            t.localRef = it->ref;
            t.localImpact = it->impact;
            std::copy(it->point, it->point + 3, t.localPoint);
            g_loose.erase(it);
            break;
        }
        if (g_told.size() >= 256) g_told.pop_front();
        g_told.push_back(t);
    }
    for (const auto& h : impacts) {
        if (h.index != 0) continue;  // the first landing is the one a mark is owed for
        for (auto& t : g_told)
            if (t.shot.shooter == h.shooter && t.shot.seq == h.seq && !t.impactTold) {
                t.impactTold = true;
                t.point = h.point;
                t.normal = h.normal;
                t.impactAt = now;
                ++g_landings;
                break;
            }
    }
}

void onFrame() {
    if (!g_on) return;
    const auto now = clock::now();
    std::vector<Told> fire, mark;
    {
        std::scoped_lock lock(g_mtx);
        for (std::size_t i = 0; i < g_told.size(); ++i) {
            auto& t = g_told[i];
            if (t.state == State::Waiting && now - t.at >= kGrace) {
                // One fill for the whole volley: a shotgun's pellets are told one by one,
                // and firing the weapon once makes them all.
                fire.push_back(t);
                for (auto& o : g_told)
                    if (o.state == State::Waiting && o.shot.shooter == t.shot.shooter &&
                        (o.at > t.at ? o.at - t.at : t.at - o.at) <= kVolley)
                        o.state = State::Filled;
            }
            if (t.impactTold && !t.impactDone && t.state != State::Waiting && now - t.impactAt >= kImpactWait) {
                t.impactDone = true;
                if (t.localImpact) {
                    ++g_landingsMatched;
                    const float dx = t.localPoint[0] - t.point.x, dy = t.localPoint[1] - t.point.y,
                                dz = t.localPoint[2] - t.point.z;
                    g_landingOff += std::sqrt(dx * dx + dy * dy + dz * dz);
                } else {
                    mark.push_back(t);
                }
            }
        }
        for (const auto& t : g_told)
            if (now - t.at > kForget) {
                if (t.state == State::Paired) ++g_paired;
            }
        std::erase_if(g_told, [&](const Told& t) { return now - t.at > kForget; });
        const auto before = g_loose.size();
        std::erase_if(g_loose, [&](const Loose& l) { return now - l.at > kLooseKeep; });
        g_unannounced.fetch_add(before - g_loose.size(), std::memory_order_relaxed);
    }
    for (const auto& t : fire) {
        auto* actor = actorOf(t.shot.shooter);
        const bool fired = g_fill && fireFor(actor, t.shot);
        if (fired) ++g_filled;
        else ++g_fillRefused;
        if (g_logs++ < 80)
            LOG_I(Sync, "shot sync: avatar {}'s shot {} with {} was not fired by its stand-in within {} ms: {}", t.shot.shooter,
                  t.shot.seq, nameOf(t.shot.weapon), kGrace.count(),
                  fired ? "fired for it through the game's fire task"
                        : !g_fill ? "left out (standin_shot_fill 0)" : "the game could not fire for it");
    }
    for (const auto& t : mark) {
        auto* actor = actorOf(t.shot.shooter);
        const bool played = g_impactFill && playImpact(actor, t);
        if (played) ++g_landingsFilled;
        if (g_logs++ < 80)
            LOG_I(Sync, "shot sync: avatar {}'s shot {} landed at ({:.0f}, {:.0f}, {:.0f}) and our copy of it landed nowhere: {}",
                  t.shot.shooter, t.shot.seq, t.point.x, t.point.y, t.point.z,
                  played ? "the weapon's impact effect was asked for towards that point" : "no mark shown");
    }
    if (now - g_summaryAt >= std::chrono::seconds(30)) {
        g_summaryAt = now;
        const auto line = std::format(
            "shot sync: {} of our own shots and {} landings told; of {} shots told to us {} were fired by the stand-in itself, {} "
            "fired for it, {} could not be fired, {} were by players elsewhere; {} stand-in shots were turned onto their "
            "player's line, {} came with no telling; of {} landings told {} matched a copy of ours (on average {:.0f} units "
            "off), {} got the impact effect instead; {} shot sounds played alone",
            g_ownCount.load(), g_ownImpactCount.load(), g_toldCount, g_paired, g_filled, g_fillRefused, g_elsewhere,
            g_aimed.load(), g_unannounced.load(), g_landings, g_landingsMatched,
            g_landingsMatched ? g_landingOff / static_cast<double>(g_landingsMatched) : 0.0, g_landingsFilled, g_soundsPlayed);
        if (g_ownCount.load() || g_toldCount) LOG_D(Sync, "{}", line);
        std::scoped_lock lock(g_debugMtx);
        g_debug = {line};
    }
}

void clear() {
    std::scoped_lock lock(g_mtx);
    g_own.clear();
    g_handed.clear();
    g_ownImpacts.clear();
    g_sent.clear();
    g_told.clear();
    g_loose.clear();
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_debugMtx);
    return g_debug;
}

}  // namespace wp::plugin::shot_sync
