#include "locks.h"
#include "diag.h"

#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "crash_log.h"
#include "intro_skip.h"
#include "load_watch.h"
#include "objects.h"
#include "rtti_peek.h"

namespace wp::plugin::locks {
namespace {

using clock = std::chrono::steady_clock;

constexpr float kRangeMeters = 80.0f;  // how far around our character locks are read

std::atomic<bool> g_on{true}, g_active{false}, g_installed{false}, g_canSet{false}, g_canMark{false};
std::mutex             g_mtx;  // g_out
std::vector<LockState> g_out;

// Game thread only.
std::unordered_map<std::uint32_t, bool> g_known;    // how each lock stood when we last looked (true = locked)
std::unordered_map<std::uint32_t, bool> g_waiting;  // others' word about what isn't loaded here yet
clock::time_point g_lookAt{}, g_waitAt{}, g_summaryAt{};
std::uint64_t     g_sentCount = 0, g_got = 0, g_done = 0, g_same = 0, g_late = 0, g_failed = 0;
int               g_logs = 0;

std::string consoleId(std::uint32_t id) {
    const auto text = std::format("{:08X}", id);
    return text[0] >= 'A' ? std::format("\"{}\"", text) : text;
}

std::string nameOfRef(RE::TESObjectREFR* ref) {
    auto* base = ref ? ref->GetObjectReference() : nullptr;
    if (!base) return "unknown";
    const auto name = RE::TESFullName::GetFullName(*base);
    return name.empty() ? std::format("{:08X}", base->GetFormID()) : std::format("{:08X} '{}'", base->GetFormID(), name);
}

RE::TESObjectREFR* loadedRef(std::uint32_t id) {
    auto* form = RE::TESForm::GetFormByID(id);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (!ref || ref->IsDeleted() || ref->IsDisabled() || !ref->parentCell || !ref->Get3D()) return nullptr;
    return ref;
}

RE::REFR_LOCK* lockOf(RE::TESObjectREFR* ref) {
    auto* extra = ref && ref->extraList ? ref->extraList->GetByType<RE::ExtraLock>() : nullptr;
    return extra ? extra->lock : nullptr;
}

bool isLocked(RE::TESObjectREFR* ref) {
    const auto* lock = lockOf(ref);
    return lock && (lock->flags & static_cast<std::uint8_t>(RE::REFR_LOCK::Flags::kLocked)) != 0;
}

// Does another player's word to our own reference. False when it isn't loaded here.
bool doNow(std::uint32_t id, bool locked, const std::string& who) {
    auto* ref = loadedRef(id);
    if (!ref) return false;
    // What the others already know needs no word back.
    g_known[id] = locked;
    if (isLocked(ref) == locked) {
        ++g_same;
        return true;
    }
    const char* how = "the game's own lock";
    if (auto* lock = lockOf(ref); lock && g_canSet) {
        lock->SetLocked(locked);
        // So the change is in our save too.
        if (g_canMark) ref->AddLockChange();
    }
    if (isLocked(ref) != locked) {
        how = "the console";
        intro_skip::runConsole(std::format("{}.{}", consoleId(id), locked ? "lock" : "unlock"));
    }
    const bool ok = isLocked(ref) == locked;
    if (ok) ++g_done;
    else ++g_failed;
    if (g_logs < 300) {
        ++g_logs;
        if (ok)
            LOG_I(Sync, "locks: {} {} {:08X} ({}); done here too (by {})", who, locked ? "locked" : "unlocked", id, nameOfRef(ref),
                  how);
        else
            LOG_W(Sync, "locks: {} {} {:08X} ({}), but ours is still {} after the game's own lock and the console", who,
                  locked ? "locked" : "unlocked", id, nameOfRef(ref), locked ? "unlocked" : "locked");
    }
    return true;
}

void tell(std::uint32_t id, bool locked, RE::TESObjectREFR* ref) {
    {
        std::scoped_lock lock(g_mtx);
        if (g_out.size() < 256) g_out.push_back({kNoPlayer, id, locked});
    }
    ++g_sentCount;
    if (g_logs < 300) {
        ++g_logs;
        LOG_I(Sync, "locks: {:08X} ({}) is {} in our game; the others are told", id, nameOfRef(ref),
              locked ? "locked again" : "unlocked now");
    }
}

// The locks around us: each one that changed since we last looked goes to the others.
void look() {
    std::unordered_set<std::uint32_t> seen;
    for (const auto& r : objects::nearbyLocks(kRangeMeters)) {
        auto* ref = r.get();
        const auto id = ref->GetFormID();
        seen.insert(id);
        const bool locked = isLocked(ref);
        const auto [it, added] = g_known.try_emplace(id, locked);
        if (added) {
            // Never looked at before: as the game laid it out (or as our save has it). No news.
            continue;
        }
        if (it->second != locked) {
            it->second = locked;
            tell(id, locked, ref);
        }
    }
    // A lock we knew as locked whose reference has no lock at all any more: unlocked too.
    for (auto& [id, locked] : g_known) {
        if (!locked || seen.count(id)) continue;
        auto* ref = loadedRef(id);
        if (!ref || lockOf(ref)) continue;  // not loaded here now, or only out of range
        locked = false;
        tell(id, false, ref);
    }
    if (g_known.size() > 20000) g_known.clear();
}

}  // namespace

void configure(const Settings& s) { g_on = s.syncLocks; }

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "locks: sync_locks 0; a lock one player opens stays locked for the others");
        return;
    }
    const auto set = RE::ID::REFR_LOCK::SetLocked;
    const auto mark = RE::ID::TESObjectREFR::AddLockChange;
    const auto known = [](const auto& id) { return crash_log::knowsId(id.id()) && rtti::inGameImage(id.address()); };
    g_canSet = known(set);
    g_canMark = known(mark);
    LOG_I(Sync, "locks: watching the locks around our character (sync_locks = 1, within {:.0f} m); others' changes are done {}",
          kRangeMeters, g_canSet ? "by the game's own lock, the console's lock/unlock if that fails"
                                 : "by the console's lock/unlock (no address for the game's own)");
}

std::vector<LockState> take() {
    g_active = true;
    std::vector<LockState> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_out);
    return out;
}

void apply(const LockState& l) {
    if (!g_on || !l.ref) return;
    ++g_got;
    const auto who = l.player == kNoPlayer ? std::string("earlier in the session someone")
                                           : std::format("player {}", static_cast<int>(l.player));
    if (doNow(l.ref, l.locked, who)) {
        g_waiting.erase(l.ref);
        return;
    }
    if (g_waiting.size() < 4000 || g_waiting.count(l.ref)) g_waiting[l.ref] = l.locked;
}

int stateHere(std::uint32_t id) {
    if (!g_on) return -1;
    auto* ref = loadedRef(id);
    if (!ref || ref->As<RE::Actor>()) return -1;
    return isLocked(ref) ? 1 : 0;
}

void onFrame() {
    if (!g_on || !g_active) return;
    const auto now = clock::now();
    // While a loading screen is up the world is being put together: nothing to read yet.
    // And what stands behind it may be another save, with its locks as they were then:
    // that is no news for the others, so we start looking afresh (the host tells a guest
    // how the locks stand once the loading screen is over).
    if (load_watch::loading()) {
        g_known.clear();
        return;
    }
    // Others' word first, so what loads here unlocked by them is never taken for our own news.
    if (!g_waiting.empty() && now - g_waitAt >= std::chrono::milliseconds(500)) {
        g_waitAt = now;
        int tried = 0;
        for (auto it = g_waiting.begin(); it != g_waiting.end() && tried < 200; ++tried) {
            if (doNow(it->first, it->second, "another player (while it was not loaded here)")) {
                ++g_late;
                it = g_waiting.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (now - g_lookAt >= std::chrono::milliseconds(500)) {
        g_lookAt = now;
        look();
    }
    if (now - g_summaryAt >= std::chrono::seconds(30)) {
        g_summaryAt = now;
        if (g_sentCount || g_got)
            LOG_I(Sync, "locks: so far {} of ours told, {} heard ({} done here, {} already so, {} done on loading, {} failed), "
                        "{} waiting to load, {} known",
                  g_sentCount, g_got, g_done, g_same, g_late, g_failed, g_waiting.size(), g_known.size());
    }
}

void clear() {
    g_active = false;
    g_known.clear();
    g_waiting.clear();
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

}  // namespace wp::plugin::locks
