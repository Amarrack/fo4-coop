#include "gore.h"
#include "combat_fx.h"
#include "diag.h"

#include <array>
#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "load_watch.h"
#include "main_thread.h"
#include "npcs.h"
#include "objects.h"
#include "puppets.h"

namespace wp::plugin::gore {
namespace {

using clock = std::chrono::steady_clock;

constexpr float kRangeMeters = 60.0f;  // how far around our character actors are watched

// The game's body parts by number, as its scripts name them (Actor.psc, Dismember).
constexpr std::array<const char*, 25> kParts = {
    "Torso",     "Head1",     "Eye",        "LookAt",    "Fly Grab",  "Head2",     "LeftArm1", "LeftArm2", "RightArm1",
    "RightArm2", "LeftLeg1",  "LeftLeg2",   "LeftLeg3",  "RightLeg1", "RightLeg2", "RightLeg3", "Brain",   "Weapon",
    "Root",      "COM",       "Pelvis",     "Camera",    "Offset Root", "Left Foot", "Right Foot"};
// The ones that can come off a body: torso, heads, arms, legs, brain, weapon, pelvis, feet.
constexpr std::uint32_t kWatched = (1u << 0) | (1u << 1) | (1u << 5) | (0xFu << 6) | (0x3Fu << 10) | (1u << 16) | (1u << 17) |
                                   (1u << 20) | (1u << 23) | (1u << 24);

std::atomic<bool> g_on{true}, g_installed{false}, g_active{false}, g_weHost{false};
std::mutex            g_mtx;  // g_out, g_debug
std::vector<LimbsOff> g_out;
std::vector<std::string> g_debug;

// Game thread only.
struct Seen {
    float             health = 1.f;
    bool              dead = false;
    clock::time_point deadAt{};
    clock::time_point dirtyUntil{};   // asked often until then
    clock::time_point askAt{};        // not before
    bool              asking = false; // the "any limb off?" question is out
    int               answersDue = 0; // per-limb answers still to come
    std::uint32_t     off = 0;        // body parts off in our game (seen or done by us)
    std::uint32_t     theirs = 0;     // ... of which on another player's word
    clock::time_point lastSeen{};
};
std::unordered_map<std::uint32_t, Seen>          g_seen;  // by OUR reference id
std::unordered_map<std::uint32_t, std::uint32_t> g_want;  // by the HOST's id: off in someone's game
clock::time_point g_lookAt{}, g_debugAt{};
std::uint64_t     g_asked = 0, g_unanswered = 0, g_found = 0, g_told = 0, g_heard = 0, g_done = 0, g_refused = 0;
int               g_logs = 0;
bool              g_refusalLogged = false;

std::string partsOf(std::uint32_t limbs) {
    std::string out;
    for (std::size_t i = 0; i < kParts.size(); ++i)
        if (limbs & (1u << i)) out += (out.empty() ? "" : ", ") + std::string(kParts[i]);
    return out.empty() ? "none" : out;
}

std::string nameOf(RE::Actor* actor) {
    const auto* npc = actor ? actor->GetNPC() : nullptr;
    const auto name = npc ? RE::TESFullName::GetFullName(*npc) : std::string_view{};
    return name.empty() ? "unnamed" : std::string(name);
}

RE::Actor* actorOf(std::uint32_t ourRef) {
    auto* form = RE::TESForm::GetFormByID(ourRef);
    auto* actor = form ? form->As<RE::Actor>() : nullptr;
    return actor && !actor->IsDeleted() && !actor->IsDisabled() && actor->Get3D() ? actor : nullptr;
}

float healthOf(RE::Actor* actor) {
    auto* avs = RE::ActorValue::GetSingleton();
    return avs && avs->health ? actor->GetActorValue(*avs->health) : 0.f;
}

// A body part of ours turned out to be off.
void found(std::uint32_t ourRef, int part) {
    const auto it = g_seen.find(ourRef);
    if (it == g_seen.end()) return;
    auto& s = it->second;
    const std::uint32_t bit = 1u << part;
    if (s.off & bit) return;
    s.off |= bit;
    ++g_found;
    const auto hostRef = npcs::hostIdOf(ourRef, g_weHost);
    auto* actor = actorOf(ourRef);
    if (!hostRef) {
        if (g_logs < 400) {
            ++g_logs;
            LOG_I(Sync, "gore: {:08X} ({}) lost its {} in our game; the host doesn't have this actor, so nobody is told", ourRef,
                  nameOf(actor), kParts[part]);
        }
        return;
    }
    // Already off on another player's word (they told us before our own game got there).
    if (g_want[hostRef] & bit) return;
    g_want[hostRef] |= bit;
    {
        std::scoped_lock lock(g_mtx);
        if (g_out.size() < 256) g_out.push_back({kNoPlayer, hostRef, bit});
    }
    ++g_told;
    combat_fx::ownLimbOff(hostRef, ourRef);  // three at once with the perk is a Bloody Mess
    if (g_logs < 400) {
        ++g_logs;
        LOG_I(Sync, "gore: {:08X} ({}) lost its {} in our game; the others are told (host's id {:08X})", ourRef, nameOf(actor),
              kParts[part], hostRef);
    }
}

// Asks the game which body parts of `actor` are off: first whether any is, then each one.
void ask(std::uint32_t ourRef, RE::Actor* actor, Seen& s) {
    s.asking = true;
    ++g_asked;
    const bool sent = scriptIsDismembered(actor, "", [ourRef](bool answered, bool any) {
        const auto it = g_seen.find(ourRef);
        if (it == g_seen.end()) return;
        auto& seen = it->second;
        seen.asking = false;
        if (!answered) {
            ++g_unanswered;
            return;
        }
        if (!any) return;
        auto* a = actorOf(ourRef);
        if (!a) return;
        for (int part = 0; part < static_cast<int>(kParts.size()); ++part) {
            const std::uint32_t bit = 1u << part;
            if (!(kWatched & bit) || (seen.off & bit)) continue;
            const bool asked = scriptIsDismembered(a, kParts[part], [ourRef, part](bool ok, bool off) {
                const auto found_it = g_seen.find(ourRef);
                if (found_it == g_seen.end()) return;
                if (found_it->second.answersDue > 0) --found_it->second.answersDue;
                if (ok && off) found(ourRef, part);
            });
            if (asked) ++seen.answersDue;
        }
    });
    if (!sent) {
        s.asking = false;
        ++g_refused;
        if (!g_refusalLogged) {
            g_refusalLogged = true;
            LOG_W(Sync, "gore: the game refused the question \"is a limb off?\" for {:08X} ({}); limbs our game takes off can't "
                        "be told to the others",
                  ourRef, nameOf(actor));
        }
    }
}

// Takes off our copy what is off elsewhere.
void takeOff(std::uint32_t ourRef, RE::Actor* actor, Seen& s, std::uint32_t limbs) {
    for (int part = 0; part < static_cast<int>(kParts.size()); ++part) {
        const std::uint32_t bit = 1u << part;
        if (!(limbs & bit)) continue;
        const bool sent = scriptDismember(actor, kParts[part], false);
        s.off |= bit;      // whatever comes of it: asked once
        s.theirs |= bit;
        if (sent) ++g_done;
        else ++g_refused;
        if (g_logs < 400) {
            ++g_logs;
            LOG_I(Sync, "gore: {:08X} ({}) has lost its {} in another player's game; taken off ours too: {}", ourRef, nameOf(actor),
                  kParts[part], sent ? "call sent" : "call REFUSED");
        }
    }
}

void look(clock::time_point now) {
    int asks = 0;
    for (const auto& r : objects::nearbyActors(kRangeMeters)) {
        auto* actor = r->As<RE::Actor>();
        if (!actor) continue;
        const auto id = actor->GetFormID();
        const bool dead = actor->lifeState == 1 || actor->lifeState == 2;  // dying or dead
        const float health = healthOf(actor);
        const auto [it, fresh] = g_seen.try_emplace(id);
        auto& s = it->second;
        s.lastSeen = now;
        if (fresh) {
            s.health = health;
            s.dead = dead;
            // A body that already lay there: asked once, it may be in pieces.
            if (dead) s.dirtyUntil = now + std::chrono::milliseconds(600);
        } else {
            if (health < s.health - 0.5f) s.dirtyUntil = now + std::chrono::seconds(3);
            if (dead && !s.dead) {
                s.deadAt = now;
                s.dirtyUntil = now + std::chrono::seconds(6);
            }
            s.health = health;
            s.dead = dead;
        }
        // Others' word first.
        if (const auto hostRef = npcs::hostIdOf(id, g_weHost)) {
            if (const auto want = g_want.find(hostRef); want != g_want.end()) {
                const std::uint32_t todo = want->second & ~s.off & kLimbBits;
                if (todo) takeOff(id, actor, s, todo);
            }
        }
        // A fresh body can still lose limbs to shots and blasts: asked now and then for a while.
        const bool body = s.dead && s.deadAt != clock::time_point{} && now - s.deadAt < std::chrono::seconds(90);
        const bool due = now < s.dirtyUntil ? now >= s.askAt : (body && now >= s.askAt + std::chrono::seconds(4));
        if (due && !s.asking && s.answersDue == 0 && asks < 6) {
            ++asks;
            s.askAt = now + std::chrono::milliseconds(400);
            ask(id, actor, s);
        }
    }
    if (g_seen.size() > 2000)
        std::erase_if(g_seen, [&](const auto& kv) { return now - kv.second.lastSeen > std::chrono::minutes(2); });
}

}  // namespace

void configure(const Settings& s) { g_on = s.syncGore; }

void install() {
    if (g_installed.exchange(true)) return;
    LOG_I(Sync, "gore: limbs that come off in one player's game {} (sync_gore = {}; actors within {:.0f} m are watched)",
          g_on.load() ? "come off in every game" : "stay on in the others'", g_on.load(), kRangeMeters);
}

void setHost(bool host) { g_weHost = host; }

std::vector<LimbsOff> take() {
    g_active = true;
    std::vector<LimbsOff> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_out);
    return out;
}

void apply(const LimbsOff& l) {
    if (!g_on || !l.actor || !(l.limbs & kLimbBits)) return;
    ++g_heard;
    if (g_want.size() > 20000) g_want.clear();
    const std::uint32_t news = l.limbs & kLimbBits & ~g_want[l.actor];
    g_want[l.actor] |= l.limbs & kLimbBits;
    if (news && g_logs < 400) {
        ++g_logs;
        LOG_I(Sync, "gore: {} the host's actor {:08X} lost: {}",
              l.player == kNoPlayer ? std::string("earlier in the session") : std::format("in player {}'s game", static_cast<int>(l.player)),
              l.actor, partsOf(news));
    }
}

void onFrame() {
    if (!g_on || !g_active || !g_installed) return;
    const auto now = clock::now();
    if (load_watch::loading()) {
        // Another save may stand behind the loading screen: what we knew of our own copies is void.
        g_seen.clear();
        return;
    }
    if (now - g_lookAt >= std::chrono::milliseconds(250)) {
        g_lookAt = now;
        look(now);
    }
    if (now - g_debugAt >= std::chrono::seconds(1)) {
        g_debugAt = now;
        auto line = std::format("gore: sync_gore {}; watching {} actors; asked {} times ({} unanswered, {} refused); limbs found off "
                                "here {}, told {}; heard {} messages, taken off here {}; {} actors with limbs off in the party",
                                g_on.load(), g_seen.size(), g_asked, g_unanswered, g_refused, g_found, g_told, g_heard, g_done,
                                g_want.size());
        std::scoped_lock lock(g_mtx);
        g_debug = {std::move(line)};
    }
}

void clear() {
    g_active = false;
    g_seen.clear();
    g_want.clear();
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::gore
