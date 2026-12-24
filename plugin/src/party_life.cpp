#include "party_life.h"
#include "session_role.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <mutex>

#include "crash_log.h"
#include "diag.h"
#include "dlc.h"
#include "intro_skip.h"
#include "overlay.h"
#include "party_hits.h"
#include "puppets.h"
#include "rtti_peek.h"
#include "screen_fx.h"

namespace wp::plugin::party_life {
namespace {

using clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

constexpr std::uint32_t kStimpak = 0x00023736;
constexpr std::uint32_t kCaps = 0x0000000F;
constexpr std::uint32_t kPlayerBase = 0x00000007;
constexpr std::uint32_t kWorkbench = 0x000C1AEB;        // the record every settlement's workbench is placed from
constexpr std::uint32_t kSanctuaryBench = 0x000250FE;   // Sanctuary's workbench: where we go when no settlement is owned
constexpr float         kUnitsPerMeter = 70.f;

std::atomic<bool>          g_on{true}, g_ownDown{false}, g_busy{false};
std::atomic<std::uint32_t> g_downMask{0};   // one bit per other player who is down
int   g_key = 0x48;                         // H
float g_reviveHealth = 30.f;                // percent of full health after a revive, and what a stimpak heals
bool  g_dlcRespawn = true;                 // INI dlc_respawn: regroup inside the DLC region the party fell in
float g_wipeCaps = 10.f;                    // percent of our caps left where we fell
float g_giveUpSec = 3.f;
float g_range = 3.f;                        // meters to a partner for the key

std::mutex               g_mtx;   // g_out, g_banner, g_debug
Outbox                   g_out;
Banner                   g_banner;
std::vector<std::string> g_debug;

// Our own character.
enum class Phase { Up, Down, Rising, Respawning };
Phase                g_phase = Phase::Up;
bool                 g_inSession = false, g_host = false;
PlayerId             g_we = kNoPlayer;
std::vector<Partner> g_partners;
clock::time_point    g_phaseAt{}, g_upSince{}, g_keySince{}, g_nextUse{}, g_wipeAt{}, g_gaveUpAt{};
bool                 g_needUpFirst = false;   // after getting up: the game must show us up before "down" counts again
bool                 g_keyWas = false, g_gaveUp = false, g_wipePending = false;
int                  g_step = 0, g_downLooks = 0;
clock::time_point    g_stepAt{};              // when the current respawn step began
bool                 g_healAgain = false;     // respawn: the heal was sent a second time
std::uint32_t        g_place = 0;
int                  g_downs = 0, g_revived = 0, g_respawns = 0, g_holds = 0, g_given = 0;
// Where our character last stood outdoors: "nearest settlement" is measured from there
// when it is indoors.
RE::NiPoint3  g_lastOutdoors{};
std::uint32_t g_lastWorld = 0;
bool          g_haveOutdoors = false;
// Every settlement workbench of the game, read once.
std::vector<std::uint32_t> g_benches;
bool                       g_benchesRead = false;

const char* phaseName(Phase p) {
    switch (p) {
        case Phase::Up: return "up";
        case Phase::Down: return "DOWN";
        case Phase::Rising: return "getting up";
        case Phase::Respawning: return "going to a settlement";
    }
    return "?";
}

void hud(const std::string& text) { RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true); }

void setBanner(std::string title, std::string line) {
    std::scoped_lock lock(g_mtx);
    g_banner.title = std::move(title);
    g_banner.line = std::move(line);
}

float healthOf(RE::Actor* a, float* full = nullptr) {
    auto* avs = RE::ActorValue::GetSingleton();
    if (!a || !avs || !avs->health) return 1.f;
    if (full) *full = a->GetPermanentActorValue(*avs->health);
    return a->GetActorValue(*avs->health);
}

// Down as the game has it: an essential actor out of health (life states 7 and 8), or no
// health left at all.
bool gameSaysDown(RE::PlayerCharacter* p) {
    const auto life = static_cast<unsigned>(p->lifeState);
    return life == 7u || life == 8u || healthOf(p) <= 0.f;
}

std::string nameOf(PlayerId id) {
    if (id == g_we) return "you";
    for (const auto& p : g_partners)
        if (p.id == id && !p.name.empty()) return p.name;
    return id == sessionHost() ? "the host" : std::format("player {}", static_cast<int>(id));
}

std::string keyName() {
    if ((g_key >= 'A' && g_key <= 'Z') || (g_key >= '0' && g_key <= '9')) return std::string(1, static_cast<char>(g_key));
    return std::format("key {:02X}", g_key);
}

// How many of an item our character carries; -1 when the game function isn't known.
int countOf(RE::PlayerCharacter* player, std::uint32_t item) {
    static const bool known = [] {
        const auto id = RE::ID::TESObjectREFR::GetInventoryObjectCount;
        const bool ok = crash_log::knowsId(id.id()) && rtti::inGameImage(id.address());
        if (!ok) LOG_W(Sync, "life: the Address Library has no inventory count (id {}); stimpaks and caps can't be counted", id.id());
        return ok;
    }();
    if (!known) return -1;
    auto* form = RE::TESForm::GetFormByID(item);
    auto* object = form ? form->As<RE::TESBoundObject>() : nullptr;
    return object ? static_cast<int>(player->GetInventoryObjectCount(object)) : -1;
}

template <class F>
void post(F&& fill) {
    std::scoped_lock lock(g_mtx);
    fill(g_out);
}

void setPartnerDown(PlayerId id, bool down) {
    if (id >= 32) return;
    if (down) g_downMask.fetch_or(1u << id);
    else g_downMask.fetch_and(~(1u << id));
}

// ---- settlements ----------------------------------------------------------------------

void readBenches() {
    g_benchesRead = true;
    g_benches.clear();
    std::size_t forms = 0;
    {
        const auto& [map, lock] = RE::TESForm::GetAllForms();
        RE::BSAutoReadLock l{lock};
        if (map) {
            for (const auto& entry : *map) {
                ++forms;
                auto* form = entry.second;
                if (!form || !form->Is(RE::ENUM_FORM_ID::kREFR)) continue;
                auto* ref = form->As<RE::TESObjectREFR>();
                auto* base = ref ? ref->GetObjectReference() : nullptr;
                if (base && dlc::isWorkbenchBase(base->GetFormID())) g_benches.push_back(form->GetFormID());
            }
        }
    }
    std::sort(g_benches.begin(), g_benches.end());
    LOG_I(Sync, "life: {} settlement workbenches found among {} records of the game", g_benches.size(), forms);
}

bool ownedByPlayer(RE::TESObjectREFR* ref) {
    static const bool known = [] {
        const auto id = RE::ID::TESObjectREFR::GetOwner;
        const bool ok = crash_log::knowsId(id.id()) && rtti::inGameImage(id.address());
        if (!ok) LOG_W(Sync, "life: the Address Library has no owner check (id {}); respawns go to Sanctuary", id.id());
        return ok;
    }();
    if (!known) return false;
    auto* owner = ref->GetOwner();
    return owner && owner->GetFormID() == kPlayerBase;
}

// The settlement our player owns that is nearest to `from` (a spot outdoors in worldspace
// `world`), as its workbench's id; `known` false = there is nothing to measure from.
// The Commonwealth, Far Harbor's island and Nuka-World are regions of their own: the party
// regroups in the one it fell in. With no settlement owned there, that is where everyone
// first arrives in a DLC's region (the dock, the station), and Sanctuary's workbench in
// the Commonwealth.
std::uint32_t pickPlace(const RE::NiPoint3& from, std::uint32_t world, bool known, const char* forWhom) {
    if (!g_benchesRead) readBenches();
    const auto region = dlc::regionOfWorld(world);
    std::uint32_t best = 0;
    float bestDist = 0.f;
    int owned = 0, elsewhere = 0;
    std::string ownedList;
    for (const auto id : g_benches) {
        auto* form = RE::TESForm::GetFormByID(id);
        auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
        if (!ref || ref->IsDeleted() || !ownedByPlayer(ref)) continue;
        ++owned;
        const auto pos = ref->GetPosition();
        auto* cell = ref->parentCell;
        const bool indoors = cell && cell->IsInterior();
        const std::uint32_t itsWorld = cell && !indoors && cell->worldSpace ? cell->worldSpace->GetFormID() : 0u;
        // Only a settlement outdoors in the same world counts as near; one in another world
        // of the same region (Nuka-World's market) is at least in reach.
        const bool sameWorld = !world || !itsWorld || itsWorld == world;
        const bool reachable = !indoors && (sameWorld || (known && dlc::regionOfWorld(itsWorld) == region));
        const float meters = std::sqrt((pos.x - from.x) * (pos.x - from.x) + (pos.y - from.y) * (pos.y - from.y)) / kUnitsPerMeter;
        if (ownedList.size() < 600)
            ownedList += std::format("{:08X} ({}{:.0f} m), ", id, indoors ? "indoors, " : reachable ? "" : "another world, ", meters);
        if (!reachable) {
            ++elsewhere;
            continue;
        }
        if (!known) {
            // Nothing to measure from (the session began indoors): Sanctuary if owned, else the first.
            if (!best || id == kSanctuaryBench) best = id;
            continue;
        }
        // Distances only mean something inside one world.
        const float dist = sameWorld ? meters : id == kSanctuaryBench ? 0.9e9f : 1.0e9f;
        if (!best || dist < bestDist) {
            best = id;
            bestDist = dist;
        }
    }
    // Nothing owned in reach: the region's own arrival point, when it has one.
    std::uint32_t fallback = kSanctuaryBench;
    const char* fallbackName = "Sanctuary";
    if (known && g_dlcRespawn) {
        if (const auto arrival = dlc::arrivalPlace(region)) {
            auto* form = RE::TESForm::GetFormByID(arrival);
            if (form && form->As<RE::TESObjectREFR>()) {
                fallback = arrival;
                fallbackName = region == dlc::Region::FarHarbor ? "Far Harbor's dock" : "Nuka-Station";
            } else {
                LOG_W(Sync, "life: the arrival marker {:08X} of {} isn't in our game; Sanctuary instead", arrival,
                      dlc::regionName(region));
            }
        }
    }
    LOG_I(Sync, "life: respawn place for {} (fell in {}, world {:08X}): {} settlements owned [{}], {} of them not reachable "
                "from here; picked {:08X}{}",
          forWhom, known ? dlc::regionName(region) : "a place not known", world, owned, ownedList.empty() ? "none" : ownedList,
          elsewhere, best ? best : fallback,
          !best ? std::format(" ({}: nothing owned in reach)", fallbackName)
                : known && bestDist < 1.0e8f ? std::format(" ({:.0f} m away)", bestDist)
                : known ? " (in another part of this region)" : " (no position to measure from)");
    return best ? best : fallback;
}

// ---- our own character ------------------------------------------------------------------

void setPhase(Phase p) {
    g_phase = p;
    g_busy = p != Phase::Up;
    g_phaseAt = clock::now();
    g_step = 0;
}

void goDown(RE::PlayerCharacter* player) {
    float full = 0.f;
    const float hp = healthOf(player, &full);
    ++g_downs;
    setPhase(Phase::Down);
    g_upSince = {};
    g_gaveUp = false;
    g_keySince = {};
    g_ownDown = true;
    const bool sent = scriptNoBleedoutRecovery(player, true);
    post([](Outbox& o) { o.life = true; });
    LOG_I(Sync, "life: we are DOWN (time {} this session): health {:.0f} of {:.0f}, life state {}; stay-down switch {}. "
                "A partner's stimpak gets us up; holding {} for {:.0f} s gives up",
          g_downs, hp, full, static_cast<unsigned>(player->lifeState), sent ? "sent" : "REFUSED", keyName(), g_giveUpSec);
    hud("You are down. A partner can revive you with a stimpak.");
}

// Getting up at once. Healed and with the stay-down switch off, the game still leaves our
// character on the ground for 12 to 14 s (third and fifth Steam test); scripts can't cut
// that short. The game keeps a "down" timer per actor (and an older bleed-out timer): after
// a heal both are read twice, a moment apart, and one that is running is run out. What
// they read, what was written and when the game stood us up are all logged, so the next
// test shows whether this is the right timer. INI revive_instant.
struct Hurry {
    bool              on = false, first = false, wrote = false;
    clock::time_point healAt{}, firstAt{}, lookAt{};
    float             down0 = 0.f, bleed0 = 0.f;
    int               looks = 0, compares = 0;
    const char*       why = "";
};
Hurry g_hurry;
bool  g_instant = true;

struct Timers {
    bool   haveDown = false, haveBleed = false;
    float  down = 0.f, death = 0.f, bleed = 0.f;
    float* downAt = nullptr;
    float* bleedAt = nullptr;
};
Timers readTimers(RE::PlayerCharacter* player) {
    Timers t;
    auto* process = player->currentProcess;
    if (!process) return t;
    auto* base = reinterpret_cast<unsigned char*>(process);
    float pair[2] = {};
    if (rtti::copyBytes(base + offsetof(RE::AIProcess, essentialDownTimer), pair, sizeof(pair))) {
        t.haveDown = true;
        t.down = pair[0];
        t.death = pair[1];
        t.downAt = reinterpret_cast<float*>(base + offsetof(RE::AIProcess, essentialDownTimer));
    }
    void* middleHigh = nullptr;
    if (rtti::copyBytes(base + offsetof(RE::AIProcess, middleHigh), &middleHigh, sizeof(middleHigh)) && middleHigh) {
        auto* at = static_cast<unsigned char*>(middleHigh) + offsetof(RE::MiddleHighProcessData, bleedoutTimer);
        if (rtti::copyBytes(at, &t.bleed, sizeof(t.bleed))) {
            t.haveBleed = true;
            t.bleedAt = reinterpret_cast<float*>(at);
        }
    }
    return t;
}

// One timer: running down gets what is left taken away, running up gets pushed far past
// any limit, standing still is left alone.
std::string runOut(const char* name, bool have, float before, float now, float* at) {
    if (!have || !at) return std::format("{} unreadable", name);
    const float change = now - before;
    if (!std::isfinite(now) || std::abs(now) > 100000.f) return std::format("{} reads {:.2f}: not a timer, left alone", name, now);
    if (change < -0.05f && now > 0.05f) {
        *at = 0.02f;
        return std::format("{} {:.2f} -> {:.2f} (running down): set to 0.02", name, before, now);
    }
    if (change > 0.05f) {
        *at = now + 600.f;
        return std::format("{} {:.2f} -> {:.2f} (running up): set to {:.0f}", name, before, now, now + 600.f);
    }
    return std::format("{} {:.2f} -> {:.2f} (not running): left alone", name, before, now);
}

void hurryStart(const char* why, clock::time_point now) {
    g_hurry = {};
    g_hurry.on = true;
    g_hurry.healAt = now;
    g_hurry.why = why;
}

// Every look while a heal waits for the game to stand us up.
void hurry(RE::PlayerCharacter* player, clock::time_point now, bool down) {
    auto& h = g_hurry;
    if (!h.on) return;
    const float since = std::chrono::duration<float>(now - h.healAt).count();
    if (!down) {
        LOG_I(Sync, "life: on our feet {:.1f} s after the heal ({}; revive_instant = {}, a timer was {})", since, h.why,
              g_instant ? 1 : 0, h.wrote ? "run out" : "NOT changed");
        h.on = false;
        return;
    }
    if (since > 30.f) {
        LOG_W(Sync, "life: 30 s after the heal ({}) the game still has us down; no longer watching the timers", h.why);
        h.on = false;
        return;
    }
    const Timers t = readTimers(player);
    if (!h.first) {
        h.first = true;
        h.firstAt = h.lookAt = now;
        h.down0 = t.down;
        h.bleed0 = t.bleed;
        LOG_I(Sync, "life: timers right after the heal ({}): down timer {}, death time {:.2f}, bleed-out timer {}; life state {}, "
                    "health {:.0f}",
              h.why, t.haveDown ? std::format("{:.2f}", t.down) : std::string("unreadable"), t.death,
              t.haveBleed ? std::format("{:.2f}", t.bleed) : std::string("unreadable"),
              static_cast<unsigned>(player->lifeState), healthOf(player));
        return;
    }
    // Every third of a second until a timer is seen running (the stay-down switch is turned
    // off by a script call, which can land a few frames late): compare with the last look.
    if (!h.wrote && now - h.lookAt > milliseconds(350)) {
        const float gap = std::chrono::duration<float>(now - h.lookAt).count();
        const bool downRuns = t.haveDown && std::abs(t.down - h.down0) > 0.05f;
        const bool bleedRuns = t.haveBleed && std::abs(t.bleed - h.bleed0) > 0.05f;
        ++h.compares;
        if (!g_instant) {
            if (h.compares <= 3)
                LOG_I(Sync, "life: {:.2f} s later: down timer {:.2f} -> {:.2f}, bleed-out timer {:.2f} -> {:.2f}; revive_instant 0, "
                            "nothing changed",
                      gap, h.down0, t.down, h.bleed0, t.bleed);
        } else if (downRuns || bleedRuns) {
            h.wrote = true;
            const auto a = runOut("down timer", t.haveDown, h.down0, t.down, t.downAt);
            const auto b = runOut("bleed-out timer", t.haveBleed, h.bleed0, t.bleed, t.bleedAt);
            LOG_I(Sync, "life: {:.1f} s after the heal: {}; {}", since, a, b);
        } else if (h.compares <= 3 || h.compares % 6 == 0) {
            LOG_I(Sync, "life: {:.1f} s after the heal no timer is running yet (down timer {:.2f}, bleed-out timer {:.2f}, life "
                        "state {}); looking again",
                  since, t.down, t.bleed, static_cast<unsigned>(player->lifeState));
        }
        h.down0 = t.down;
        h.bleed0 = t.bleed;
        h.lookAt = now;
        return;
    }
    // Once a second while we still lie there: what the timers do after the write.
    if (h.wrote && now - h.lookAt > std::chrono::seconds(1) && h.looks < 30) {
        h.lookAt = now;
        ++h.looks;
        LOG_D(Sync, "life: still down {:.1f} s after the heal: down timer {:.2f}, death time {:.2f}, bleed-out timer {:.2f}, "
                    "life state {}, health {:.0f}",
              since, t.down, t.death, t.bleed, static_cast<unsigned>(player->lifeState), healthOf(player));
    }
}

// Health back and the stay-down switch off: the game stands our character up by itself.
void standUp(RE::PlayerCharacter* player, float percent, bool limbs, const char* why) {
    auto* avs = RE::ActorValue::GetSingleton();
    float full = 0.f;
    const float before = healthOf(player, &full);
    const bool sent = scriptNoBleedoutRecovery(player, false);
    bool reset = false;
    if (limbs) reset = scriptResetHealthAndLimbs(player);
    if (avs && avs->health && full > 0.f && !limbs) {
        const float want = full * std::clamp(percent, 1.f, 100.f) / 100.f;
        // From where the health really is: a downed character can be below zero, and a
        // heal counted from zero left it there (fifth Steam test: -30 became -2).
        if (want > before) player->RestoreActorValue(*avs->health, want - before);
    }
    g_ownDown = false;
    g_needUpFirst = true;
    hurryStart(why, clock::now());
    LOG_I(Sync, "life: getting up ({}): health {:.0f} -> {:.0f} of {:.0f}, stay-down switch off {}{}; life state {}", why,
          before, healthOf(player), full, sent ? "sent" : "REFUSED", limbs ? (reset ? ", full heal sent" : ", full heal REFUSED") : "",
          static_cast<unsigned>(player->lifeState));
}

// The game got our character up although nobody revived it (the stay-down switch didn't
// hold): out of health again, so it goes back down.
void holdDown(RE::PlayerCharacter* player) {
    auto* avs = RE::ActorValue::GetSingleton();
    if (!avs || !avs->health) return;
    const float hp = healthOf(player);
    ++g_holds;
    if (g_holds <= 10)
        LOG_W(Sync, "life: the game stood us up by itself (health {:.0f}, life state {}) although nobody revived us; "
                    "taking the health away again (time {})",
              hp, static_cast<unsigned>(player->lifeState), g_holds);
    scriptNoBleedoutRecovery(player, true);
    if (hp > 0.f) {
        const party_hits::RealDamage real;
        player->ModActorValue(RE::ACTOR_VALUE_MODIFIER::kDamage, *avs->health, -(hp + 1.f));
    }
    g_upSince = {};
}

void startRespawn(std::uint32_t place, bool everyone) {
    setPhase(Phase::Respawning);
    g_place = place ? place : kSanctuaryBench;
    g_wipePending = false;
    ++g_respawns;
    LOG_I(Sync, "life: respawn {} for us ({}): going to {:08X}", g_respawns,
          everyone ? "the whole party was down" : "we gave up waiting", g_place);
    hud(everyone ? "Everyone went down. The party regroups at a settlement." : "You gave up. Regrouping at a settlement.");
}

// How far our character is from the respawn place, in metres; negative when it is in
// another area (another cell indoors, another world) or the place isn't known.
float metersFromPlace(RE::PlayerCharacter* player) {
    auto* form = RE::TESForm::GetFormByID(g_place);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (!ref) return -1.f;
    const auto ours = areaOf(player), its = areaOf(ref);
    if (its && ours != its) return -1.f;
    const auto a = player->GetPosition(), b = ref->GetPosition();
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z)) / kUnitsPerMeter;
}

bool arrived(RE::PlayerCharacter* player) {
    const float m = metersFromPlace(player);
    return m >= 0.f && m < 40.f;
}

// A respawn, step by step. The order matters (third Steam test): the game takes about
// 12 s to stand a healed character up, and a move asked for while it still lies there
// does nothing. So: caps, heal, wait until the game shows us up, move, check, and move
// a second way when the first did nothing.
void runRespawn(RE::PlayerCharacter* player, clock::time_point now) {
    const auto since = now - g_phaseAt;
    const bool down = gameSaysDown(player);
    setBanner("REGROUPING", g_step == 2 ? "Getting back up, then going to a settlement." : "Going to a settlement.");
    if (g_step == 0) {
        // Part of our caps stays where we fell.
        g_step = 1;
        const int caps = countOf(player, kCaps);
        const int leave = caps > 0 ? static_cast<int>(static_cast<float>(caps) * std::clamp(g_wipeCaps, 0.f, 100.f) / 100.f) : 0;
        if (leave > 0) intro_skip::runConsole(std::format("player.drop {:X} {}", kCaps, leave));
        const auto pos = player->GetPosition();
        LOG_I(Sync, "life: {} of our {} caps left at ({:.0f}, {:.0f}, {:.0f}) (wipe_caps = {:.0f}%)", leave, caps, pos.x, pos.y,
              pos.z, g_wipeCaps);
        if (leave > 0) hud(std::format("You dropped {} caps where you fell.", leave));
    } else if (g_step == 1 && since > milliseconds(300)) {
        g_step = 2;
        g_upSince = {};
        g_healAgain = false;
        standUp(player, 100.f, true, "respawn");
        post([](Outbox& o) { o.life = false; });
    } else if (g_step == 2) {
        // Wait for the game to get our character on its feet, and a moment more for the
        // animation to end.
        if (!down) {
            if (g_upSince == clock::time_point{}) g_upSince = now;
        } else {
            g_upSince = {};
            if (!g_healAgain && since > std::chrono::seconds(16)) {
                g_healAgain = true;
                LOG_W(Sync, "life: 14 s after the heal the game still has us down (health {:.0f}, life state {}); "
                            "sending the heal again",
                      healthOf(player), static_cast<unsigned>(player->lifeState));
                scriptNoBleedoutRecovery(player, false);
                scriptResetHealthAndLimbs(player);
            }
        }
        const bool up = g_upSince != clock::time_point{} && now - g_upSince > milliseconds(800);
        const bool tooLong = since > std::chrono::seconds(26);
        if (up || tooLong) {
            g_step = 3;
            g_stepAt = now;
            auto* form = RE::TESForm::GetFormByID(g_place);
            if (!form || !form->As<RE::TESObjectREFR>()) {
                LOG_W(Sync, "life: place {:08X} isn't in our game; going to Sanctuary instead", g_place);
                g_place = kSanctuaryBench;
            }
            const auto pos = player->GetPosition();
            LOG_I(Sync, "life: {} {:.1f} s after the heal (life state {}); moving from ({:.0f}, {:.0f}, {:.0f}) in cell {:08X} to "
                        "{:08X} (console player.moveto)",
                  up ? "on our feet" : "STILL DOWN", std::chrono::duration<float>(since).count() - 0.3f,
                  static_cast<unsigned>(player->lifeState), pos.x, pos.y, pos.z,
                  player->parentCell ? player->parentCell->GetFormID() : 0u, g_place);
            intro_skip::runConsole(std::format("player.moveto {:08X}", g_place));
        }
    } else if (g_step == 3 && now - g_stepAt > milliseconds(3000)) {
        // Did the move happen? If not, the same through the script call.
        if (arrived(player)) {
            g_step = 5;
            g_stepAt = now;
        } else {
            g_step = 4;
            g_stepAt = now;
            auto* form = RE::TESForm::GetFormByID(g_place);
            const bool sent = scriptMoveTo(player, form ? form->As<RE::TESObjectREFR>() : nullptr);
            LOG_W(Sync, "life: 3 s after player.moveto we are not at {:08X} ({:.0f} m away, cell {:08X}); script MoveTo {}",
                  g_place, metersFromPlace(player), player->parentCell ? player->parentCell->GetFormID() : 0u,
                  sent ? "sent" : "REFUSED");
        }
    } else if ((g_step == 4 && now - g_stepAt > milliseconds(4000)) || (g_step == 5 && now - g_stepAt > milliseconds(1000))) {
        const auto pos = player->GetPosition();
        float full = 0.f;
        const float hp = healthOf(player, &full);
        const bool there = arrived(player);
        LOG_I(Sync, "life: after the respawn we are at ({:.0f}, {:.0f}, {:.0f}) in cell {:08X}, {} the place {:08X} "
                    "({:.0f} m), health {:.0f} of {:.0f}, life state {}{}",
              pos.x, pos.y, pos.z, player->parentCell ? player->parentCell->GetFormID() : 0u, there ? "at" : "NOT AT", g_place,
              metersFromPlace(player), hp, full, static_cast<unsigned>(player->lifeState),
              gameSaysDown(player) ? ": STILL DOWN by the game" : "");
        if (!there) hud("The move to the settlement did not work. This is in the log for the next fix.");
        // Going down blurs the screen; an effect that stays after getting up is taken off.
        if (screen_fx::blurStuck()) {
            LOG_I(Sync, "life: the screen is still blurred after the respawn; stopping the screen effects");
            screen_fx::stopEffects("after a respawn");
        }
        setPhase(Phase::Up);
        setBanner("", "");
    }
}

// Our own stand-in of a partner, if it is close enough for the key.
struct Near {
    const Partner* partner = nullptr;
    float          meters = 0.f;
    float          health = 1.f;
};
Near nearestPartner(RE::PlayerCharacter* player) {
    Near best;
    const auto here = player->GetPosition();
    for (const auto& s : Puppets::get().standIns()) {
        const Partner* who = nullptr;
        for (const auto& p : g_partners)
            if (p.avatar == s.avatar) who = &p;
        if (!who || !s.actor) continue;
        const auto pos = s.actor->GetPosition();
        const float meters = std::sqrt((pos.x - here.x) * (pos.x - here.x) + (pos.y - here.y) * (pos.y - here.y) +
                                       (pos.z - here.z) * (pos.z - here.z)) / kUnitsPerMeter;
        if (meters > g_range) continue;
        // A downed partner first, then the nearest.
        const bool down = isDown(who->id);
        const bool bestDown = best.partner && isDown(best.partner->id);
        if (!best.partner || (down && !bestDown) || (down == bestDown && meters < best.meters)) best = {who, meters, s.state.health};
    }
    return best;
}

void useKey(RE::PlayerCharacter* player, const Near& near, clock::time_point now) {
    if (now < g_nextUse) return;
    g_nextUse = now + milliseconds(1500);
    if (!near.partner) {
        hud("No partner close enough for a stimpak.");
        return;
    }
    const bool down = isDown(near.partner->id);
    const int stimpaks = countOf(player, kStimpak);
    if (stimpaks == 0) {
        hud(down ? std::format("You need a stimpak to revive {}.", near.partner->name) : "You have no stimpak.");
        LOG_I(Sync, "life: key pressed next to {} ({}), but we carry no stimpak", near.partner->name, down ? "down" : "up");
        return;
    }
    if (!down && near.health >= 0.99f) {
        hud(std::format("{} is at full health.", near.partner->name));
        return;
    }
    ++g_given;
    LOG_I(Sync, "life: asking the host to use one of our {} stimpaks on {} (player {}, {:.1f} m away, {}, health {:.0f}%)",
          stimpaks, near.partner->name, static_cast<int>(near.partner->id), near.meters, down ? "down" : "up",
          near.health * 100.f);
    post([id = near.partner->id](Outbox& o) { o.stimpaks.push_back(id); });
}

void publishDebug(RE::PlayerCharacter* player) {
    std::vector<std::string> lines;
    float full = 0.f;
    const float hp = healthOf(player, &full);
    lines.push_back(std::format("we are {} (health {:.0f} of {:.0f}, life state {}); down {} times, respawned {}, stimpaks given {}",
                                phaseName(g_phase), hp, full, static_cast<unsigned>(player->lifeState), g_downs, g_respawns, g_given));
    std::string down;
    for (const auto& p : g_partners)
        if (isDown(p.id)) down += p.name + ", ";
    lines.push_back(down.empty() ? "no partner is down" : "down: " + down);
    std::scoped_lock lock(g_mtx);
    g_debug = std::move(lines);
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.downed;
    g_key = s.reviveKey > 0 ? s.reviveKey : 0x48;
    g_reviveHealth = s.reviveHealth;
    g_instant = s.reviveInstant;
    g_wipeCaps = s.wipeCaps;
    g_dlcRespawn = s.dlcRespawn;
    g_giveUpSec = (std::max)(1.f, s.giveUpSeconds);
    g_range = (std::max)(1.f, s.reviveRange);
    static bool logged = false;
    if (!logged) {
        logged = true;
        LOG_I(Sync, "life: downed {} (needs player_essential = 1: {}), revive key {}, revive_health {:.0f}%, wipe_caps {:.0f}%, "
                    "give up after {:.0f} s, reach {:.1f} m",
              s.downed, s.playerEssential, keyName(), g_reviveHealth, g_wipeCaps, g_giveUpSec, g_range);
    }
}

bool enabled() { return g_on; }

Outbox take() {
    std::scoped_lock lock(g_mtx);
    Outbox out = std::move(g_out);
    g_out = {};
    return out;
}

bool isDown() { return g_ownDown; }
bool busy() { return g_busy; }
bool isDown(PlayerId id) { return id < 32 && (g_downMask.load() >> id) & 1u; }

Banner banner() {
    std::scoped_lock lock(g_mtx);
    return g_banner;
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

void update(PlayerId we, bool host, const std::vector<Partner>& partners) {
    if (!g_on) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;
    const auto now = clock::now();
    if (!g_inSession) {
        g_inSession = true;
        LOG_I(Sync, "life: session started: at no health our character goes down and waits for a stimpak ({} near a "
                    "partner); with everyone down the party respawns at a settlement",
              keyName());
    }
    g_we = we;
    g_host = host;
    g_partners = partners;
    // A partner who left isn't down anymore.
    for (PlayerId id = 0; id < 32; ++id) {
        if (!isDown(id)) continue;
        bool here = false;
        for (const auto& p : partners) here = here || p.id == id;
        if (!here) setPartnerDown(id, false);
    }
    if (auto* cell = player->parentCell; cell->IsExterior()) {
        g_lastOutdoors = player->GetPosition();
        g_lastWorld = cell->worldSpace ? cell->worldSpace->GetFormID() : 0u;
        g_haveOutdoors = true;
    }

    const bool down = gameSaysDown(player);
    hurry(player, now, down);
    const auto life = static_cast<unsigned>(player->lifeState);
    const auto* ui = RE::UI::GetSingleton();
    const bool typing = overlay::isOpen() || (ui && ui->menuMode != 0);
    const bool key = !typing && overlay::keyHeld(g_key);
    const bool pressed = key && !g_keyWas;
    g_keyWas = key;

    // Host: every player is down, and the few seconds to take it in are over.
    if (g_host && g_wipePending && now >= g_wipeAt) {
        g_wipePending = false;
        const auto place = pickPlace(g_lastOutdoors, g_lastWorld, g_haveOutdoors, "the whole party");
        post([place](Outbox& o) { o.respawns.push_back({kNoPlayer, place}); });
    }

    switch (g_phase) {
        case Phase::Up: {
            if (g_needUpFirst) {
                if (!down) g_needUpFirst = false;
                else if (now - g_phaseAt > std::chrono::seconds(20)) {
                    LOG_W(Sync, "life: 20 s after getting up the game still has us down (health {:.0f}, life state {}); "
                                "trying the full heal",
                          healthOf(player), life);
                    scriptNoBleedoutRecovery(player, false);
                    scriptResetHealthAndLimbs(player);
                    g_phaseAt = now;
                }
            } else if (down && life != 1u && life != 2u) {
                // Three looks in a row (about 150 ms), so one odd reading can't put us down.
                if (++g_downLooks >= 3) {
                    g_downLooks = 0;
                    goDown(player);
                    break;
                }
            } else {
                g_downLooks = 0;
            }
            const Near near = nearestPartner(player);
            if (near.partner && isDown(near.partner->id)) {
                const int stimpaks = countOf(player, kStimpak);
                setBanner("", stimpaks == 0 ? std::format("{} is down. You need a stimpak to revive them.", near.partner->name)
                                            : std::format("[{}] Revive {} (uses 1 stimpak)", keyName(), near.partner->name));
            } else {
                setBanner("", "");
            }
            if (pressed) useKey(player, near, now);
            break;
        }
        case Phase::Down: {
            // The game may stand us up by itself; only a stimpak or a respawn should.
            if (!down) {
                if (g_upSince == clock::time_point{}) g_upSince = now;
                else if (now - g_upSince > milliseconds(1500)) holdDown(player);
            } else {
                g_upSince = {};
            }
            // Holding the key gives up.
            float held = 0.f;
            if (key && !g_gaveUp && !g_wipePending) {
                if (g_keySince == clock::time_point{}) g_keySince = now;
                held = std::chrono::duration<float>(now - g_keySince).count();
                if (held >= g_giveUpSec) {
                    g_gaveUp = true;
                    g_gaveUpAt = now;
                    LOG_I(Sync, "life: we give up waiting for a stimpak ({} held {:.0f} s)", keyName(), g_giveUpSec);
                    if (g_host) {
                        const auto place = pickPlace(g_lastOutdoors, g_lastWorld, g_haveOutdoors, "us (we gave up)");
                        post([place](Outbox& o) { o.respawns.push_back({sessionHost(), place}); });
                    } else {
                        post([](Outbox& o) { o.giveUp = true; });
                    }
                }
            } else if (!key) {
                g_keySince = {};
                // No answer to giving up within 10 s (the host may not have these rules on): ask again.
                if (g_gaveUp && now - g_gaveUpAt > std::chrono::seconds(10)) g_gaveUp = false;
            }
            if (g_wipePending) setBanner("EVERYONE IS DOWN", "The party regroups at a settlement.");
            else if (g_gaveUp) setBanner("YOU ARE DOWN", "Giving up: regrouping at a settlement.");
            else if (held > 0.f)
                setBanner("YOU ARE DOWN", std::format("Giving up in {:.0f} ...", std::ceil((std::max)(0.f, g_giveUpSec - held))));
            else
                setBanner("YOU ARE DOWN", std::format("A partner can revive you with a stimpak. Hold [{}] to give up and "
                                                      "respawn alone at a settlement.",
                                                      keyName()));
            break;
        }
        case Phase::Rising: {
            // The game takes its time to stand a healed character up (12 s in the third test).
            setBanner("REVIVED", "Getting back up ...");
            if (!down || now - g_phaseAt > std::chrono::seconds(20)) {
                LOG_I(Sync, "life: {:.1f} s after the stimpak: health {:.0f}, life state {}{}",
                      std::chrono::duration<float>(now - g_phaseAt).count(), healthOf(player), life,
                      down ? ": STILL DOWN by the game" : ": up");
                setPhase(Phase::Up);
            }
            break;
        }
        case Phase::Respawning: {
            runRespawn(player, now);
            break;
        }
    }
    static clock::time_point nextDebug{};
    if (now >= nextDebug) {
        nextDebug = now + milliseconds(500);
        publishDebug(player);
    }
}

void onLife(const PlayerLife& l) {
    if (!g_on || l.player == g_we) return;
    const bool was = isDown(l.player);
    setPartnerDown(l.player, l.down);
    if (was == l.down) return;
    LOG_I(Sync, "life: {} (player {}) is {}", nameOf(l.player), static_cast<int>(l.player), l.down ? "DOWN" : "up again");
    hud(l.down ? std::format("{} is down! Get close and press {} to revive (1 stimpak).", nameOf(l.player), keyName())
               : std::format("{} is back up.", nameOf(l.player)));
}

void onStimpak(const StimpakUsed& u) {
    if (!g_on) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (u.revived) setPartnerDown(u.target, false);
    if (u.by == g_we) {
        intro_skip::runConsole(std::format("player.removeitem {:08X} 1", kStimpak));
        LOG_I(Sync, "life: our stimpak {} {} (player {}); one taken from our pack", u.revived ? "revived" : "healed",
              nameOf(u.target), static_cast<int>(u.target));
        hud(std::format("You {} {}.", u.revived ? "revived" : "healed", nameOf(u.target)));
        return;
    }
    if (u.target != g_we) {
        LOG_I(Sync, "life: {} {} {}", nameOf(u.by), u.revived ? "revived" : "healed", nameOf(u.target));
        if (u.revived) hud(std::format("{} revived {}.", nameOf(u.by), nameOf(u.target)));
        return;
    }
    if (!player) return;
    if (u.revived || g_phase == Phase::Down) {
        ++g_revived;
        standUp(player, g_reviveHealth, false, "a partner's stimpak");
        setPhase(Phase::Rising);
        hud(std::format("{} revived you.", nameOf(u.by)));
    } else {
        auto* avs = RE::ActorValue::GetSingleton();
        float full = 0.f;
        const float before = healthOf(player, &full);
        if (avs && avs->health && full > 0.f)
            player->RestoreActorValue(*avs->health, full * std::clamp(g_reviveHealth, 1.f, 100.f) / 100.f);
        LOG_I(Sync, "life: {} used a stimpak on us: health {:.0f} -> {:.0f} of {:.0f}", nameOf(u.by), before, healthOf(player), full);
        hud(std::format("{} used a stimpak on you.", nameOf(u.by)));
    }
}

void onRespawn(const PartyRespawn& r) {
    if (!g_on) return;
    const bool everyone = r.player == kNoPlayer;
    if (everyone) g_downMask = 0;
    else setPartnerDown(r.player, false);
    if (everyone || r.player == g_we) {
        startRespawn(r.place, everyone);
        return;
    }
    LOG_I(Sync, "life: {} gave up waiting and goes to settlement {:08X}", nameOf(r.player), r.place);
    hud(std::format("{} gave up and respawns at a settlement.", nameOf(r.player)));
}

void onWipe() {
    if (!g_on) return;
    // A few seconds to take it in; the place is picked on the next update after that.
    g_wipePending = true;
    g_wipeAt = clock::now() + milliseconds(3000);
    LOG_I(Sync, "life (host): every player is down; the party respawns in 3 s");
}

void onGiveUp(PlayerId player) {
    if (!g_on) return;
    // Measured from where that player's stand-in is in our world.
    RE::NiPoint3 from = g_lastOutdoors;
    std::uint32_t world = g_lastWorld;
    bool known = g_haveOutdoors;
    for (const auto& s : Puppets::get().standIns()) {
        bool theirs = false;
        for (const auto& p : g_partners) theirs = theirs || (p.id == player && p.avatar == s.avatar);
        if (!theirs || !s.actor || !s.actor->parentCell || !s.actor->parentCell->IsExterior()) continue;
        from = s.actor->GetPosition();
        world = s.actor->parentCell->worldSpace ? s.actor->parentCell->worldSpace->GetFormID() : 0u;
        known = true;
    }
    const auto place = pickPlace(from, world, known, nameOf(player).c_str());
    post([player, place](Outbox& o) { o.respawns.push_back({player, place}); });
}

void sessionEnded() {
    if (!g_inSession) return;
    g_inSession = false;
    g_downMask = 0;
    g_wipePending = false;
    setBanner("", "");
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (g_phase != Phase::Up && player) {
        // Alone again: nobody could revive us.
        standUp(player, g_reviveHealth, false, "the session is over");
        g_needUpFirst = false;
    }
    g_ownDown = false;
    setPhase(Phase::Up);
    LOG_I(Sync, "life: session over: went down {} times, revived {} times, respawned {} times, stimpaks given {}, the game "
                "stood us up by itself {} times",
          g_downs, g_revived, g_respawns, g_given, g_holds);
    g_downs = g_revived = g_respawns = g_given = g_holds = 0;
    {
        std::scoped_lock lock(g_mtx);
        g_out = {};
        g_debug.clear();
    }
}

void afterLoad() {
    // The loaded save has its own health; whatever was going on is over.
    g_benchesRead = false;
    g_haveOutdoors = false;
    if (g_phase == Phase::Up) return;
    LOG_I(Sync, "life: a save was loaded while we were {}; we count as up again", phaseName(g_phase));
    setPhase(Phase::Up);
    g_needUpFirst = false;
    g_ownDown = false;
    g_wipePending = false;
    setBanner("", "");
    if (g_inSession) post([](Outbox& o) { o.life = false; });
}

}  // namespace wp::plugin::party_life
