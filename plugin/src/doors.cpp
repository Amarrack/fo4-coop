#include "doors.h"
#include "diag.h"

#include <atomic>
#include <chrono>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "crash_log.h"
#include "intro_skip.h"
#include "rtti_peek.h"

namespace wp::plugin::doors {
namespace {

using clock = std::chrono::steady_clock;
using OPEN = RE::BGSOpenCloseForm::OPEN_STATE;

std::atomic<bool> g_on{true}, g_active{false}, g_installed{false}, g_canRead{false}, g_canSet{false};
std::mutex                 g_mtx;        // g_activated, g_out
std::vector<std::uint32_t> g_activated;  // what our own character just activated
std::vector<OpenState>     g_out;

// Game thread only.
struct Watch {
    int               sent = -1;           // -1 nothing yet, 0 closed, 1 open: what the others last heard
    clock::time_point since{}, closedAt{};
    bool              closed = false;
};
std::unordered_map<std::uint32_t, Watch> g_watch;    // what our character opened, until it is shut again
std::unordered_map<std::uint32_t, bool>  g_waiting;  // others' word about what isn't loaded here yet
clock::time_point g_lookAt{}, g_waitAt{}, g_summaryAt{};
std::uint64_t     g_sentCount = 0, g_got = 0, g_done = 0, g_same = 0, g_late = 0, g_noAnim = 0;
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

// A door or a container: the things of the world that open and close with a player's hand.
bool opensAndCloses(RE::TESObjectREFR* ref) {
    auto* base = ref ? ref->GetObjectReference() : nullptr;
    return base && (base->Is(RE::ENUM_FORM_ID::kDOOR) || base->Is(RE::ENUM_FORM_ID::kCONT));
}

bool isLoadDoor(RE::TESObjectREFR* ref) {
    return ref->extraList && ref->extraList->HasType(RE::EXTRA_DATA_TYPE::kTeleport);
}

RE::TESObjectREFR* loadedRef(std::uint32_t id) {
    auto* form = RE::TESForm::GetFormByID(id);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (!ref || ref->IsDeleted() || ref->IsDisabled() || !ref->parentCell || !ref->Get3D()) return nullptr;
    return ref;
}

// 1 open (or opening), 0 closed (or closing), -1 it has no open and close of its own.
int stateOf(RE::TESObjectREFR* ref) {
    switch (RE::BGSOpenCloseForm::GetOpenState(ref)) {
        case OPEN::kOpen:
        case OPEN::kOpening: return 1;
        case OPEN::kClosed:
        case OPEN::kClosing: return 0;
        default: return -1;
    }
}

class Sink final : public RE::BSTEventSink<RE::TESActivateEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::TESActivateEvent& e, RE::BSTEventSource<RE::TESActivateEvent>*) override {
        if (!g_on.load(std::memory_order_relaxed) || !g_active.load(std::memory_order_relaxed))
            return RE::BSEventNotifyControl::kContinue;
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* what = e.objectActivated.get();
        if (!player || e.actionRef.get() != player || !what) return RE::BSEventNotifyControl::kContinue;
        const auto id = what->GetFormID();
        // Something the game made while playing has another id in every game.
        if (id >= 0xFF000000u || !opensAndCloses(what)) return RE::BSEventNotifyControl::kContinue;
        std::scoped_lock lock(g_mtx);
        if (g_activated.size() < 64) g_activated.push_back(id);
        return RE::BSEventNotifyControl::kContinue;
    }
};
Sink g_sink;

// Does another player's word to our own reference. False when it isn't loaded here.
bool doNow(std::uint32_t id, bool open, bool snap, const std::string& who) {
    auto* ref = loadedRef(id);
    if (!ref) return false;
    const int now = stateOf(ref);
    if (now < 0) {
        ++g_noAnim;
        if (g_logs < 300) {
            ++g_logs;
            LOG_I(Sync, "doors: {} {} {:08X} ({}), which has no open and close in our game; left alone", who,
                  open ? "opened" : "closed", id, nameOfRef(ref));
        }
        return true;
    }
    // Ours too: what the others already know needs no word back.
    if (auto w = g_watch.find(id); w != g_watch.end()) w->second.sent = open ? 1 : 0;
    if (now == (open ? 1 : 0)) {
        ++g_same;
        return true;
    }
    if (g_canSet) RE::BGSOpenCloseForm::SetOpenState(ref, open, snap);
    else intro_skip::runConsole(std::format("{}.setopenstate {}", consoleId(id), open ? 1 : 0));
    ++g_done;
    if (g_logs < 300) {
        ++g_logs;
        LOG_I(Sync, "doors: {} {} {:08X} ({}); done here too{}", who, open ? "opened" : "closed", id, nameOfRef(ref),
              snap ? " (at once, no animation)" : "");
    }
    return true;
}

// Our watched references: each change of their open state goes to the others.
void look(clock::time_point now) {
    std::vector<std::uint32_t> fresh;
    {
        std::scoped_lock lock(g_mtx);
        fresh.swap(g_activated);
    }
    for (const auto id : fresh) {
        auto [it, added] = g_watch.try_emplace(id);
        it->second.since = now;
        it->second.closed = false;
        if (added && g_watch.size() > 64) g_watch.erase(it);
    }
    for (auto it = g_watch.begin(); it != g_watch.end();) {
        auto& w = it->second;
        auto* ref = loadedRef(it->first);
        if (!ref || isLoadDoor(ref) || now - w.since > std::chrono::minutes(10)) {
            it = g_watch.erase(it);
            continue;
        }
        const int state = stateOf(ref);
        if (state < 0) {
            it = g_watch.erase(it);
            continue;
        }
        if (state != w.sent) {
            w.sent = state;
            {
                std::scoped_lock lock(g_mtx);
                if (g_out.size() < 256) g_out.push_back({kNoPlayer, it->first, state == 1});
            }
            ++g_sentCount;
            if (g_logs < 300) {
                ++g_logs;
                LOG_I(Sync, "doors: we {} {:08X} ({}); the others are told", state == 1 ? "opened" : "closed", it->first,
                      nameOfRef(ref));
            }
        }
        // Shut for a few seconds: nothing more to watch until our character touches it again.
        if (state == 0) {
            if (!w.closed) {
                w.closed = true;
                w.closedAt = now;
            } else if (now - w.closedAt > std::chrono::seconds(3)) {
                it = g_watch.erase(it);
                continue;
            }
        } else {
            w.closed = false;
        }
        ++it;
    }
}

}  // namespace

void configure(const Settings& s) { g_on = s.syncDoors; }

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "doors: sync_doors 0; doors and lids players open are not shared");
        return;
    }
    const auto src = RE::ID::TESActivateEvent::GetEventSource;
    const auto get = RE::ID::BGSOpenCloseForm::GetOpenState;
    const auto set = RE::ID::BGSOpenCloseForm::SetOpenState;
    const auto known = [](const auto& id) { return crash_log::knowsId(id.id()) && rtti::inGameImage(id.address()); };
    if (!known(src) || !known(get)) {
        LOG_W(Sync, "doors: the Address Library lacks the activation event (id {}) or the open state (id {}); doors are NOT shared",
              src.id(), get.id());
        g_on = false;
        return;
    }
    g_canRead = true;
    g_canSet = known(set);
    auto* source = RE::TESActivateEvent::GetEventSource();
    if (!source) {
        LOG_W(Sync, "doors: the game gave no activation event source; doors are NOT shared");
        g_on = false;
        return;
    }
    source->RegisterSink(&g_sink);
    LOG_I(Sync, "doors: watching the doors and containers our character opens (sync_doors = 1); others' are opened {}",
          g_canSet ? "by the game's own open state" : "by the console's setopenstate (no address for the game's own)");
}

std::vector<OpenState> take() {
    g_active = true;
    std::vector<OpenState> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_out);
    return out;
}

void apply(const OpenState& o) {
    if (!g_on || !g_canRead || !o.ref) return;
    ++g_got;
    // How things stood before we joined is simply so: no swing to watch.
    const bool snap = o.player == kNoPlayer;
    const auto who = o.player == kNoPlayer ? std::string("earlier in the session someone")
                                           : std::format("player {}", static_cast<int>(o.player));
    if (doNow(o.ref, o.open, snap, who)) {
        g_waiting.erase(o.ref);
        return;
    }
    if (g_waiting.size() < 4000 || g_waiting.count(o.ref)) g_waiting[o.ref] = o.open;
}

int stateHere(std::uint32_t id) {
    if (!g_on || !g_canRead) return -1;
    auto* ref = loadedRef(id);
    if (!ref || !opensAndCloses(ref) || isLoadDoor(ref)) return -1;
    return stateOf(ref);
}

void onFrame() {
    if (!g_on || !g_canRead || !g_active) return;
    const auto now = clock::now();
    if (now - g_lookAt >= std::chrono::milliseconds(100)) {
        g_lookAt = now;
        look(now);
    }
    if (!g_waiting.empty() && now - g_waitAt >= std::chrono::seconds(1)) {
        g_waitAt = now;
        int tried = 0;
        for (auto it = g_waiting.begin(); it != g_waiting.end() && tried < 200; ++tried) {
            if (doNow(it->first, it->second, true, "another player (while it was not loaded here)")) {
                ++g_late;
                it = g_waiting.erase(it);
            } else {
                ++it;
            }
        }
    }
    if (now - g_summaryAt >= std::chrono::seconds(30)) {
        g_summaryAt = now;
        if (g_sentCount || g_got)
            LOG_I(Sync, "doors: so far {} of ours told, {} heard ({} done here, {} already so, {} done on loading, {} without "
                        "open and close), {} waiting to load, {} watched",
                  g_sentCount, g_got, g_done, g_same, g_late, g_noAnim, g_waiting.size(), g_watch.size());
    }
}

void clear() {
    g_active = false;
    g_watch.clear();
    g_waiting.clear();
    std::scoped_lock lock(g_mtx);
    g_activated.clear();
    g_out.clear();
}

int openStateOf(RE::TESObjectREFR* ref) { return ref && g_canRead ? stateOf(ref) : -1; }

bool setOpenState(RE::TESObjectREFR* ref, bool open) {
    if (!ref || !g_canRead || stateOf(ref) < 0) return false;
    if (g_canSet) RE::BGSOpenCloseForm::SetOpenState(ref, open, false);
    else intro_skip::runConsole(std::format("{}.setopenstate {}", consoleId(ref->GetFormID()), open ? 1 : 0));
    return true;
}

}  // namespace wp::plugin::doors
