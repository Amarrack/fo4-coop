#include "zones.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "load_watch.h"

namespace wp::plugin::zones {
namespace {

using clock = std::chrono::steady_clock;

std::atomic<bool> g_on{true}, g_levels{true}, g_timers{true}, g_unvisited{true}, g_cleared{true};
std::atomic<int>  g_swap{1};
std::atomic<bool> g_installed{false}, g_active{false}, g_weHost{false};

std::mutex               g_mtx;  // g_out, g_debug
std::optional<Report>    g_out;
std::vector<std::string> g_debug;

// Game thread only.
clock::time_point g_zonesAt{}, g_placesAt{}, g_checkAt{}, g_debugAt{};
std::vector<PlaceState> g_placesRead;                      // host: the last full read
std::unordered_map<std::uint32_t, ZoneInfo> g_hosts;       // guest: the host's zones
std::unordered_map<std::uint32_t, bool>     g_hostCleared; // guest: the host's cleared marks
std::uint16_t g_hostLevel = 0;
std::uint32_t g_hostHours = 0;
// Guest: what our own records held before we wrote the host's into them.
std::unordered_map<std::uint32_t, RE::ENCOUNTER_ZONE_GAME_DATA> g_ourZones;
std::unordered_map<std::uint32_t, std::pair<bool, bool>>        g_ourCleared;
std::uint32_t g_inZone = 0;       // the zone our character stood in at the last look
bool          g_inZoneKnown = false;
std::uint64_t g_levelWrites = 0, g_timerWrites = 0, g_clearedWrites = 0, g_rewrites = 0, g_unknownZones = 0;
std::size_t   g_zoneCount = 0, g_lockedCount = 0, g_clearedCount = 0;
int           g_logs = 0;

std::string nameOf(const RE::TESForm* form) {
    if (!form) return "?";
    const char* id = form->GetFormEditorID();
    return id && *id ? std::string(id) : std::format("{:08X}", form->GetFormID());
}

std::uint32_t hoursNow() {
    auto* cal = RE::Calendar::GetSingleton();
    const float h = cal ? cal->GetHoursPassed() : 0.f;
    return h > 0.f ? static_cast<std::uint32_t>(h) : 0u;
}

std::uint16_t levelOfPlayer() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    const int level = player ? static_cast<int>(player->GetLevel()) : 0;
    return static_cast<std::uint16_t>(std::clamp(level, 0, 65535));
}

// The level a zone locks at for a character of level `pc`: the character's own, inside the
// zone's limits (a maximum of 0 means none; "match below minimum" lets a weak character
// keep its own level under the minimum).
std::uint16_t lockLevel(const RE::BGSEncounterZone* zone, std::uint16_t pc) {
    int level = pc;
    const int lo = zone->data.minLevel, hi = zone->data.maxLevel;
    if (hi > 0 && level > hi) level = hi;
    if (level < lo && zone->data.flags.none(RE::ENCOUNTER_ZONE_DATA::FLAG::kMatchPCBelowMin)) level = lo;
    return static_cast<std::uint16_t>((std::max)(level, 1));
}

RE::BGSEncounterZone* zoneOf(std::uint32_t id) {
    auto* form = RE::TESForm::GetFormByID(id);
    return form ? form->As<RE::BGSEncounterZone>() : nullptr;
}

std::string describe(const RE::BGSEncounterZone* z) {
    return std::format("{} (levels {} to {}{}; locked at {}, left at hour {}, entered at {}, refill at {})", nameOf(z),
                       static_cast<int>(z->data.minLevel), static_cast<int>(z->data.maxLevel),
                       z->NeverResets() ? ", never refills" : "", z->gameData.zoneLevel, z->gameData.detachTime,
                       z->gameData.attachTime, z->gameData.resetTime);
}

void hostRead(clock::time_point now) {
    auto* data = RE::TESDataHandler::GetSingleton();
    if (!data) return;
    const bool readPlaces = g_cleared && now - g_placesAt >= std::chrono::seconds(5);
    Report r;
    r.hostLevel = levelOfPlayer();
    r.hours = hoursNow();
    std::size_t locked = 0;
    for (auto* z : data->GetFormArray<RE::BGSEncounterZone>()) {
        if (!z || z->GetFormID() >= 0xFF000000u) continue;
        const auto& g = z->gameData;
        r.zones.push_back({z->GetFormID(), g.zoneLevel, g.detachTime, g.attachTime, g.resetTime});
        if (g.zoneLevel) ++locked;
    }
    g_zoneCount = r.zones.size();
    g_lockedCount = locked;
    if (readPlaces) {
        g_placesAt = now;
        g_placesRead.clear();
        std::size_t cleared = 0;
        for (auto* loc : data->GetFormArray<RE::BGSLocation>()) {
            if (!loc || loc->GetFormID() >= 0xFF000000u) continue;
            g_placesRead.push_back({loc->GetFormID(), loc->cleared});
            if (loc->cleared) ++cleared;
        }
        g_clearedCount = cleared;
    }
    r.places = g_placesRead;
    std::scoped_lock lock(g_mtx);
    g_out = std::move(r);
}

// Guest: one zone record of ours is made to hold what the host's does. True when something was written.
bool writeZone(RE::BGSEncounterZone* z, const ZoneInfo& h, bool first) {
    auto& g = z->gameData;
    const bool visited = h.level != 0 || h.attach != 0 || h.detach != 0;
    std::uint16_t level = g.zoneLevel;
    if (g_levels) {
        if (h.level) level = h.level;
        else if (g_unvisited && g_hostLevel) level = lockLevel(z, g_hostLevel);
    }
    const bool timers = g_timers && visited && !z->NeverResets();
    const bool levelOff = level != g.zoneLevel;
    const bool timersOff = timers && (g.detachTime != h.detach || g.attachTime != h.attach || g.resetTime != h.reset);
    if (!levelOff && !timersOff) return false;
    if (g_ourZones.size() < 4000) g_ourZones.try_emplace(z->GetFormID(), g);
    const auto was = g;
    if (levelOff) {
        g.zoneLevel = level;
        ++g_levelWrites;
    }
    if (timersOff) {
        g.detachTime = h.detach;
        g.attachTime = h.attach;
        g.resetTime = h.reset;
        ++g_timerWrites;
    }
    if (!first) ++g_rewrites;
    // The first round touches most zones: only the ones that matter to read are logged (a
    // level that differed), and anything our own game changed back later.
    if ((levelOff && was.zoneLevel != 0) || !first) {
        if (g_logs < 300) {
            ++g_logs;
            LOG_I(Sync, "zones: {} now follows the host{}: level {} -> {}{}{}", nameOf(z),
                  first ? "" : " again (our own game had written its own)", was.zoneLevel, g.zoneLevel,
                  h.level ? "" : " (the host has not been there: what it would lock at for the host's character)",
                  timersOff ? std::format("; left/entered/refill hours {}/{}/{} -> {}/{}/{}", was.detachTime, was.attachTime,
                                          was.resetTime, g.detachTime, g.attachTime, g.resetTime)
                            : std::string());
        }
    }
    return true;
}

void guestWriteAll(bool first) {
    int wrote = 0, missing = 0;
    for (const auto& [id, h] : g_hosts) {
        auto* z = zoneOf(id);
        if (!z) {
            ++missing;
            continue;
        }
        if (writeZone(z, h, first)) ++wrote;
    }
    g_unknownZones = static_cast<std::uint64_t>(missing);
    if (first && (wrote || missing))
        LOG_I(Sync, "zones: {} of the host's {} zones differed from ours and follow the host's now (its character is level {}, "
                    "its game hour {}; ours {}){}",
              wrote, g_hosts.size(), g_hostLevel, g_hostHours, hoursNow(),
              missing ? std::format("; {} are not in our game (another load order)", missing) : std::string());
}

void guestWriteCleared(bool first) {
    if (!g_cleared) return;
    int wrote = 0;
    for (const auto& [id, cleared] : g_hostCleared) {
        auto* form = RE::TESForm::GetFormByID(id);
        auto* loc = form ? form->As<RE::BGSLocation>() : nullptr;
        if (!loc || loc->cleared == cleared) continue;
        if (g_ourCleared.size() < 8000) g_ourCleared.try_emplace(id, std::pair{loc->cleared, loc->everCleared});
        loc->cleared = cleared;
        if (cleared) loc->everCleared = true;
        ++wrote;
        ++g_clearedWrites;
        if (g_logs < 300) {
            ++g_logs;
            LOG_I(Sync, "zones: {} is {} in the host's game; ours says the same now{}", nameOf(loc),
                  cleared ? "cleared" : "not cleared", first ? "" : " (our own game had changed it)");
        }
    }
}

// Where our own character stands: logged when it changes, on both sides, so a test log
// shows what each game thought of the place.
void noteOwnZone() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* cell = player ? player->parentCell : nullptr;
    auto* zone = cell ? cell->GetEncounterZone() : nullptr;
    const std::uint32_t id = zone ? zone->GetFormID() : 0u;
    if (g_inZoneKnown && id == g_inZone) return;
    g_inZone = id;
    g_inZoneKnown = true;
    if (!zone) {
        LOG_I(Sync, "zones: our character is in no encounter zone now (our level {}, game hour {})", levelOfPlayer(), hoursNow());
        return;
    }
    std::string hosts;
    if (!g_weHost) {
        const auto it = g_hosts.find(id);
        hosts = it == g_hosts.end() ? std::string("; the host has said nothing about it")
                                    : std::format("; the host's: locked at {}, left at hour {}, entered at {}, refill at {}",
                                                  it->second.level, it->second.detach, it->second.attach, it->second.reset);
    }
    LOG_I(Sync, "zones: our character is in zone {} now (our level {}, game hour {}){}", describe(zone), levelOfPlayer(), hoursNow(),
          hosts);
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncZones;
    g_levels = s.zoneLevels;
    g_timers = s.zoneTimers;
    g_unvisited = s.zoneUnvisited;
    g_cleared = s.syncCleared;
    g_swap = std::clamp(s.levelSwap, 0, 2);
}

void install() {
    if (g_installed.exchange(true)) return;
    auto* data = RE::TESDataHandler::GetSingleton();
    const std::size_t zones = data ? data->GetFormArray<RE::BGSEncounterZone>().size() : 0;
    const std::size_t places = data ? data->GetFormArray<RE::BGSLocation>().size() : 0;
    LOG_I(Sync, "zones: {} (sync_zones = {}, zone_levels = {}, zone_timers = {}, zone_unvisited = {}, sync_cleared = {}, level_swap "
                "= {}); the game has {} encounter zones and {} locations",
          g_on.load() ? "enemy levels and area refills follow the host's game" : "every game keeps its own", g_on.load(),
          g_levels.load(), g_timers.load(), g_unvisited.load(), g_cleared.load(), g_swap.load(), zones, places);
}

void setHost(bool host) { g_weHost = host; }

std::optional<Report> take() {
    g_active = true;
    std::scoped_lock lock(g_mtx);
    auto out = std::move(g_out);
    g_out.reset();
    return out;
}

void apply(const ZoneStates& z) {
    if (!g_on) return;
    const bool first = g_hosts.empty();
    const bool levelNews = z.hostLevel != g_hostLevel;
    g_hostLevel = z.hostLevel;
    g_hostHours = z.hours;
    for (const auto& info : z.zones)
        if (info.zone && (g_hosts.size() < 4000 || g_hosts.count(info.zone))) g_hosts[info.zone] = info;
    if (load_watch::loading()) return;  // written at the next look
    if (first || levelNews) {
        guestWriteAll(first);
    } else {
        for (const auto& info : z.zones)
            if (auto* zone = zoneOf(info.zone)) writeZone(zone, info, true);
    }
}

void apply(const PlaceStates& p) {
    if (!g_on || !g_cleared) return;
    const bool first = g_hostCleared.empty();
    for (const auto& place : p.places)
        if (place.location && (g_hostCleared.size() < 8000 || g_hostCleared.count(place.location)))
            g_hostCleared[place.location] = place.cleared;
    if (!load_watch::loading()) guestWriteCleared(first);
}

bool otherKind(std::uint32_t ours, std::uint32_t hosts) {
    const int mode = g_swap.load();
    if (!g_on || mode == 0 || !ours || !hosts || ours == hosts) return false;
    if (ours >= 0xFF000000u || hosts >= 0xFF000000u) return false;
    if (mode >= 2) return true;
    auto* a = RE::TESForm::GetFormByID(ours);
    auto* b = RE::TESForm::GetFormByID(hosts);
    const auto* mine = a ? a->As<RE::TESNPC>() : nullptr;
    const auto* theirs = b ? b->As<RE::TESNPC>() : nullptr;
    if (!mine || !theirs) return false;
    // A named, one-of-a-kind character is never swapped: it is who it is in every game.
    if (mine->IsUnique() || theirs->IsUnique()) return false;
    if (RE::TESFullName::GetFullName(*mine) != RE::TESFullName::GetFullName(*theirs)) return true;
    if (mine->actorData.level != theirs->actorData.level) return true;
    return mine->GetFormRace() != theirs->GetFormRace();
}

void onFrame() {
    if (!g_on || !g_active || !g_installed) return;
    const auto now = clock::now();
    if (load_watch::loading()) return;
    if (g_weHost) {
        if (now - g_zonesAt >= std::chrono::seconds(2)) {
            g_zonesAt = now;
            hostRead(now);
            noteOwnZone();
        }
    } else if (now - g_checkAt >= std::chrono::seconds(2)) {
        // Our own game writes a zone when our character walks in (its level, its clocks)
        // and a location when it is cleared here: back to the host's.
        g_checkAt = now;
        noteOwnZone();
        if (!g_hosts.empty()) guestWriteAll(false);
        guestWriteCleared(false);
    }
    if (now - g_debugAt >= std::chrono::seconds(1)) {
        g_debugAt = now;
        auto line = g_weHost ? std::format("zones: host; {} zones told ({} locked at a level), {} places cleared; our level {}, game "
                                           "hour {}",
                                           g_zoneCount, g_lockedCount, g_clearedCount, levelOfPlayer(), hoursNow())
                             : std::format("zones: guest; the host's {} zones known (host level {}), {} levels and {} clocks written "
                                           "into ours ({} again after our own game changed them), {} cleared marks; {} zones not in "
                                           "our game",
                                           g_hosts.size(), g_hostLevel, g_levelWrites, g_timerWrites, g_rewrites, g_clearedWrites,
                                           g_unknownZones);
        std::scoped_lock lock(g_mtx);
        g_debug = {std::move(line)};
    }
}

void clear() {
    const bool was = g_active.exchange(false);
    // A guest's records get back what they held before the session.
    if (!g_ourZones.empty() || !g_ourCleared.empty()) {
        for (const auto& [id, data] : g_ourZones)
            if (auto* z = zoneOf(id)) z->gameData = data;
        for (const auto& [id, marks] : g_ourCleared) {
            auto* form = RE::TESForm::GetFormByID(id);
            if (auto* loc = form ? form->As<RE::BGSLocation>() : nullptr) {
                loc->cleared = marks.first;
                loc->everCleared = marks.second;
            }
        }
        if (was)
            LOG_I(Sync, "zones: the session is over; {} zones and {} cleared marks of ours are back to what our own game had",
                  g_ourZones.size(), g_ourCleared.size());
    }
    g_ourZones.clear();
    g_ourCleared.clear();
    g_hosts.clear();
    g_hostCleared.clear();
    g_hostLevel = 0;
    g_inZoneKnown = false;
    g_placesRead.clear();
    g_zonesAt = g_placesAt = g_checkAt = {};
    std::scoped_lock lock(g_mtx);
    g_out.reset();
    g_debug.clear();
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::zones
