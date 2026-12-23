#include "map_markers.h"
#include "diag.h"

#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "intro_skip.h"
#include "load_watch.h"

namespace wp::plugin::map_markers {
namespace {

using clock = std::chrono::steady_clock;

constexpr std::uint8_t kBoth = kMarkerVisible | kMarkerCanTravel;

std::atomic<bool> g_on{true}, g_active{false}, g_installed{false};
std::mutex               g_mtx;  // g_out
std::vector<MarkerState> g_out;

// Game thread only.
struct Try {
    clock::time_point at{};
    std::uint8_t      want = 0;
};
std::unordered_map<std::uint32_t, std::uint8_t> g_party;  // what the party knows of each marker
std::unordered_map<std::uint32_t, Try>          g_tries;  // script calls we are waiting on
bool              g_dirty = false;       // the party knows something our game may not show yet
bool              g_useScript = true;    // the script call has not been given up on
int               g_scriptOk = 0, g_scriptFailed = 0;
clock::time_point g_scanAt{}, g_settleAt{}, g_summaryAt{};
std::uint64_t     g_told = 0, g_heard = 0, g_marked = 0, g_missing = 0;
int               g_logs = 0, g_scans = 0;

std::string consoleId(std::uint32_t id) {
    const auto text = std::format("{:08X}", id);
    return text[0] >= 'A' ? std::format("\"{}\"", text) : text;
}

RE::MapMarkerData* dataOf(RE::TESObjectREFR* ref) {
    auto* extra = ref && ref->extraList ? ref->extraList->GetByType<RE::ExtraMapMarker>() : nullptr;
    return extra ? extra->mapMarkerData : nullptr;
}

RE::MapMarkerData* dataOf(std::uint32_t id) {
    auto* form = RE::TESForm::GetFormByID(id);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    return ref && !ref->IsDeleted() ? dataOf(ref) : nullptr;
}

std::string nameOf(const RE::MapMarkerData* data) {
    const char* name = data ? data->fullName.c_str() : nullptr;
    return name && *name ? name : "";
}

const char* marks(std::uint8_t flags) {
    return (flags & kMarkerCanTravel) ? "found (fast travel open)" : "on the map";
}

// Our own game's markers: what the party does not have yet is told.
void scan() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return;
    std::size_t seen = 0, known = 0;
    std::vector<MarkerState> news;
    for (const auto& handle : player->currentMapMarkers) {
        const auto ptr = handle.get();
        auto* ref = ptr.get();
        const auto* data = dataOf(ref);
        if (!data) continue;
        ++seen;
        const std::uint8_t flags = data->flags & kBoth;
        if (!flags) continue;
        ++known;
        const auto id = ref->GetFormID();
        auto& party = g_party[id];
        if ((party | flags) == party) continue;
        party |= flags;
        news.push_back({id, party});
        if (g_logs < 80) {
            ++g_logs;
            LOG_I(Sync, "map: {:08X} '{}' is {} in our game; the others are told", id, nameOf(data), marks(party));
        }
    }
    if (g_scans++ < 3 || !news.empty())
        LOG_I(Sync, "map: {} map markers in our game's list, {} of them known to us, {} news for the party (the party knows {})", seen,
              known, news.size(), g_party.size());
    if (news.empty()) return;
    g_told += news.size();
    std::scoped_lock lock(g_mtx);
    g_out.insert(g_out.end(), news.begin(), news.end());
}

// What the party knows and our game does not show yet: marked here. The game's own script
// call first; when the marker still lacks the mark a moment later, directly.
void settle() {
    const auto now = clock::now();
    bool open = false;
    int asked = 0;
    for (const auto& [id, want] : g_party) {
        auto* data = dataOf(id);
        if (!data) continue;  // not a marker of this game (another load order): nothing to mark
        const std::uint8_t have = data->flags & kBoth;
        auto tried = g_tries.find(id);
        if ((have | want) == have) {
            if (tried != g_tries.end()) {
                ++g_scriptOk;
                ++g_marked;
                g_tries.erase(tried);
            }
            continue;
        }
        if (g_useScript && tried == g_tries.end()) {
            if (asked >= 40) {  // the rest on the next pass
                open = true;
                continue;
            }
            ++asked;
            intro_skip::runConsole(std::format("{}.cf \"ObjectReference.AddToMap\" {}", consoleId(id),
                                               (want & kMarkerCanTravel) ? "true" : "false"));
            g_tries[id] = {now, want};
            open = true;
            continue;
        }
        if (tried != g_tries.end() && now - tried->second.at < std::chrono::milliseconds(1500)) {
            open = true;
            continue;
        }
        if (tried != g_tries.end()) {
            g_tries.erase(tried);
            ++g_scriptFailed;
            if (g_scriptFailed >= 3 && !g_scriptOk && g_useScript) {
                g_useScript = false;
                LOG_W(Sync, "map: the script call (AddToMap) has not marked a marker three times; from now on markers are "
                            "marked directly");
            }
        }
        data->flags |= want;
        ++g_marked;
        if (g_logs < 120) {
            ++g_logs;
            LOG_I(Sync, "map: {:08X} '{}' marked directly as {} (it had marks {:02X})", id, nameOf(data), marks(want), have);
        }
    }
    g_dirty = open;
}

}  // namespace

void configure(const Settings& s) { g_on = s.syncMapMarkers; }

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "map: sync_map_markers 0; a place one player finds stays off the others' maps");
        return;
    }
    LOG_I(Sync, "map: the places on our map are shared with the party (sync_map_markers = 1): ours are read every two seconds, "
                "the others' are marked by the game's own script call, directly when that does not take");
}

std::vector<MarkerState> take() {
    g_active = true;
    std::vector<MarkerState> out;
    std::scoped_lock lock(g_mtx);
    if (g_out.size() <= kMaxMarkersPerMessage) {
        out.swap(g_out);
    } else {
        out.assign(g_out.begin(), g_out.begin() + static_cast<std::ptrdiff_t>(kMaxMarkersPerMessage));
        g_out.erase(g_out.begin(), g_out.begin() + static_cast<std::ptrdiff_t>(kMaxMarkersPerMessage));
    }
    return out;
}

void apply(const MapMarkers& m, const std::string& who) {
    if (!g_on) return;
    std::string firstNew;
    int newPlaces = 0;
    for (const auto& k : m.markers) {
        const std::uint8_t flags = k.flags & kBoth;
        if (!k.ref || !flags) continue;
        ++g_heard;
        if (g_party.size() >= 5000 && !g_party.count(k.ref)) continue;
        auto& party = g_party[k.ref];
        party |= flags;
        const auto* data = dataOf(k.ref);
        if (!data) {
            ++g_missing;
            continue;
        }
        if (((data->flags & kBoth) | party) == (data->flags & kBoth)) continue;  // our game has it
        g_dirty = true;
        ++newPlaces;
        if (firstNew.empty()) firstNew = nameOf(data);
        if (g_logs < 120) {
            ++g_logs;
            LOG_I(Sync, "map: {} has {:08X} '{}' as {}; ours gets the same", who.empty() ? "the party" : who, k.ref, nameOf(data),
                  marks(party));
        }
    }
    if (!newPlaces) return;
    const std::string from = who.empty() ? "The party" : who;
    if (newPlaces == 1 && !firstNew.empty())
        RE::SendHUDMessage::ShowHUDMessage(std::format("{} found {}: it is on your map.", from, firstNew).c_str(), nullptr, false, true);
    else
        RE::SendHUDMessage::ShowHUDMessage(std::format("{} shared {} places: they are on your map.", from, newPlaces).c_str(), nullptr,
                                           false, true);
}

void onFrame() {
    if (!g_on || !g_active) return;
    // While a loading screen is up nothing is read. The save behind it may know fewer
    // places than the party: everything the party knows is checked again after it.
    if (load_watch::loading()) {
        g_dirty = true;
        g_tries.clear();
        return;
    }
    const auto now = clock::now();
    // Others' places first, so what they found is never taken for our own news.
    if (now - g_settleAt >= (g_dirty ? std::chrono::milliseconds(250) : std::chrono::milliseconds(5000))) {
        g_settleAt = now;
        settle();
    }
    if (now - g_scanAt >= std::chrono::seconds(2)) {
        g_scanAt = now;
        scan();
    }
    if (now - g_summaryAt >= std::chrono::seconds(60)) {
        g_summaryAt = now;
        if (g_told || g_heard)
            LOG_I(Sync, "map: so far {} of ours told, {} heard ({} marked here: {} by the script call, {} times it did not take; {} "
                        "not markers of this game), the party knows {}",
                  g_told, g_heard, g_marked, g_scriptOk, g_scriptFailed, g_missing, g_party.size());
    }
}

void clear() {
    g_active = false;
    g_party.clear();
    g_tries.clear();
    g_dirty = false;
    g_scans = 0;
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

}  // namespace wp::plugin::map_markers
