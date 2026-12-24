#include "fates.h"
#include "diag.h"

#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "anim_drive.h"
#include "load_watch.h"
#include "npcs.h"
#include "xp.h"

namespace wp::plugin::fates {
namespace {

using clock = std::chrono::steady_clock;

constexpr int kKillTries = 4;

std::atomic<bool> g_on{true}, g_installed{false}, g_active{false}, g_weHost{false};
std::mutex               g_mtx;  // g_out, g_debug
std::vector<ActorFate>   g_out;
std::vector<std::string> g_debug;

// Game thread only.
struct Fated {
    float             hours = 0.f;   // our game hour when we heard of it
    bool              party = false;
    PlayerId          from = kNoPlayer;
    int               tries = 0;
    clock::time_point nextAt{};
    bool              logged = false;
};
std::unordered_map<std::uint32_t, Fated> g_fated;   // dead in another game, by reference id
std::unordered_set<std::uint32_t> g_alive;          // seen alive in our game this session
std::unordered_set<std::uint32_t> g_told;           // deaths we reported or took from others
clock::time_point g_lookAt{}, g_debugAt{}, g_quietUntil{};
float         g_respawnHours = 168.f;
std::uint64_t g_seen = 0, g_reported = 0, g_heard = 0, g_killed = 0, g_refused = 0, g_lapsed = 0, g_left = 0;
int           g_logs = 0;

bool isDead(const RE::Actor* a) { return a->lifeState == 1 || a->lifeState == 2; }

RE::Actor* actorOf(std::uint32_t id) {
    auto* form = RE::TESForm::GetFormByID(id);
    return form ? form->As<RE::Actor>() : nullptr;
}

std::string nameOf(RE::Actor* actor) {
    const auto* npc = actor ? actor->GetNPC() : nullptr;
    const auto name = npc ? RE::TESFullName::GetFullName(*npc) : std::string_view{};
    return name.empty() ? "unnamed" : std::string(name);
}

float hoursNow() {
    auto* cal = RE::Calendar::GetSingleton();
    return cal ? cal->GetHoursPassed() : 0.f;
}

void tell(std::uint32_t actor, bool dead, bool party) {
    std::scoped_lock lock(g_mtx);
    if (g_out.size() < 256) g_out.push_back({kNoPlayer, actor, dead, party});
}

void look(clock::time_point now) {
    // Who is alive around us, and who of those we knew alive has died.
    for (const auto id : anim_drive::liveActors(1500)) {
        if (id >= 0xFF000000u) continue;  // made while playing: another id in every game
        auto* actor = actorOf(id);
        if (!actor || actor->IsDisabled() || isDead(actor) || anim_drive::standInBaseOf(actor)) continue;
        if (g_alive.size() < 6000) g_alive.insert(id);
        const auto it = g_fated.find(id);
        if (it == g_fated.end()) {
            // The host: an actor we reported dead stands here alive again (its place refilled).
            if (g_weHost && g_told.erase(id)) {
                tell(id, false, false);
                LOG_I(Sync, "fates: {:08X} ({}) was dead and lives again in our game (its place refilled); the others are told", id,
                      nameOf(actor));
            }
            continue;
        }
        auto& f = it->second;
        // Another game runs it right now: that game's word counts, not the list's.
        if (!g_weHost && npcs::mirrored(id)) continue;
        if (now < f.nextAt || now < g_quietUntil) continue;
        const auto* record = actor->GetNPC();
        const float since = hoursNow() - f.hours;
        const bool lapsed = since >= g_respawnHours;
        const bool cantDie = record && record->IsEssential();
        if (lapsed || cantDie || f.tries >= kKillTries) {
            if (lapsed) ++g_lapsed;
            else ++g_left;
            LOG_I(Sync, "fates: {:08X} ({}) died in player {}'s game {:.0f} game hours ago and is alive in ours; {}", id, nameOf(actor),
                  static_cast<int>(f.from), since,
                  lapsed    ? "its place has had time to refill, so it lives"
                  : cantDie ? "it can't die in our game, so it lives"
                            : "it would not die here, so it is left alive");
            g_fated.erase(it);
            g_told.erase(id);
            if (g_weHost) tell(id, false, false);  // the host's game is the one everyone follows
            continue;
        }
        ++f.tries;
        f.nextAt = now + std::chrono::milliseconds(500);
        const bool sent = npcs::fateKill(id, f.tries);
        if (!sent) ++g_refused;
        if (!f.logged || !sent) {
            f.logged = true;
            if (g_logs < 300) {
                ++g_logs;
                LOG_I(Sync, "fates: {:08X} ({}) died in player {}'s game while ours was not looking{}; it dies here too (try {}): {}",
                      id, nameOf(actor), static_cast<int>(f.from), f.party ? ", killed by the party" : "", f.tries,
                      sent ? "done" : "REFUSED");
            }
        }
    }
    for (auto it = g_alive.begin(); it != g_alive.end();) {
        auto* actor = actorOf(*it);
        if (!actor) {  // unloaded with its cell
            it = g_alive.erase(it);
            continue;
        }
        if (!isDead(actor)) {
            ++it;
            continue;
        }
        const std::uint32_t id = *it;
        it = g_alive.erase(it);
        ++g_seen;
        if (const auto f = g_fated.find(id); f != g_fated.end()) {  // the death we were told about
            ++g_killed;
            g_fated.erase(f);
            continue;
        }
        if (g_told.count(id)) continue;
        // Another game runs it: that game tells (the host's own deaths are on its list).
        if (!g_weHost && npcs::mirrored(id)) continue;
        if (g_told.size() < 20000) g_told.insert(id);
        ++g_reported;
        const bool party = xp::partyKill(id);
        tell(id, true, party);
        if (g_logs < 300) {
            ++g_logs;
            LOG_I(Sync, "fates: {:08X} ({}) died in our game{}; the others are told, and their own copy dies when they get there", id,
                  nameOf(actor), party ? ", killed by the party" : "");
        }
    }
}

}  // namespace

void configure(const Settings& s) { g_on = s.syncFates; }

void install() {
    if (g_installed.exchange(true)) return;
    if (auto* gmst = RE::GameSettingCollection::GetSingleton())
        if (auto* s = gmst->GetSetting("iHoursToRespawnCell"))
            if (s->GetType() == RE::Setting::SETTING_TYPE::kInt && s->GetInt() > 0) g_respawnHours = static_cast<float>(s->GetInt());
    LOG_I(Sync, "fates: {} (sync_fates = {}); a death comes off the list after {:.0f} game hours (the game's iHoursToRespawnCell)",
          g_on.load() ? "deaths one game saw are every game's" : "off", g_on.load(), g_respawnHours);
}

void setHost(bool host) { g_weHost = host; }

std::vector<ActorFate> take() {
    g_active = true;
    std::vector<ActorFate> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_out);
    return out;
}

void apply(const ActorFate& f) {
    if (!g_on || !f.actor || f.actor >= 0xFF000000u) return;
    ++g_heard;
    if (!f.dead) {
        g_fated.erase(f.actor);
        g_told.erase(f.actor);
        npcs::forgetDeath(f.actor);
        return;
    }
    if (g_told.size() < 20000) g_told.insert(f.actor);
    // The host's own game has it loaded and alive right now: ours counts, and the others
    // hear that it lives (a guest's game let something die that ours keeps alive).
    if (g_weHost) {
        auto* actor = actorOf(f.actor);
        if (actor && !isDead(actor) && !actor->IsDisabled() && actor->parentCell && actor->Get3D()) {
            const auto* record = actor->GetNPC();
            if (record && record->IsEssential()) {
                LOG_I(Sync, "fates: player {} says {:08X} ({}) died, but it can't die in our game; it lives", static_cast<int>(f.player),
                      f.actor, nameOf(actor));
                g_told.erase(f.actor);
                tell(f.actor, false, false);
                return;
            }
        }
    }
    if (g_fated.size() >= 20000) g_fated.clear();
    auto& mine = g_fated[f.actor];
    mine.hours = hoursNow();
    mine.party = f.party;
    mine.from = f.player;
}

void onFrame() {
    if (!g_on || !g_active || !g_installed) return;
    const auto now = clock::now();
    if (load_watch::loading()) {
        // Right after a loading screen the world is still being put together.
        g_quietUntil = now + std::chrono::seconds(3);
        return;
    }
    if (now - g_lookAt >= std::chrono::milliseconds(500)) {
        g_lookAt = now;
        look(now);
    }
    if (now - g_debugAt >= std::chrono::seconds(1)) {
        g_debugAt = now;
        auto line = std::format("fates: {} deaths seen in our game, {} of them told to the others; {} heard from others, {} of ours "
                                "died after them, {} still to die when we get there ({} tries refused, {} left alive, {} lapsed)",
                                g_seen, g_reported, g_heard, g_killed, g_fated.size(), g_refused, g_left, g_lapsed);
        std::scoped_lock lock(g_mtx);
        g_debug = {std::move(line)};
    }
}

void clear() {
    g_active = false;
    g_fated.clear();
    g_alive.clear();
    g_told.clear();
    std::scoped_lock lock(g_mtx);
    g_out.clear();
    g_debug.clear();
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::fates
