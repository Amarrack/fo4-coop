#include "containers.h"
#include "diag.h"

#include <algorithm>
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

namespace wp::plugin::containers {
namespace {

using clock = std::chrono::steady_clock;
constexpr std::uint32_t kPlayerRef = 0x00000014;

std::atomic<bool> g_on{true}, g_active{false}, g_installed{false};
std::mutex                   g_mtx;      // g_out
std::vector<ContainerChange> g_out;
std::atomic<std::uint64_t>   g_seen{0}, g_sent{0}, g_skippedTemp{0};

// Game thread only.
std::unordered_map<std::uint32_t, std::vector<ContainerChange>> g_waiting;  // by container not loaded here yet
std::size_t       g_waitingCount = 0;
clock::time_point g_lookAt{}, g_summaryAt{};
std::uint64_t     g_applied = 0, g_late = 0, g_got = 0;
int               g_logs = 0;

std::string nameOf(std::uint32_t formId) {
    auto* form = RE::TESForm::GetFormByID(formId);
    if (!form) return std::format("{:08X}", formId);
    const auto name = RE::TESFullName::GetFullName(*form);
    return name.empty() ? std::format("{:08X}", formId) : std::format("{:08X} '{}'", formId, name);
}

std::string nameOfRef(RE::TESObjectREFR* ref) {
    auto* base = ref ? ref->GetObjectReference() : nullptr;
    return base ? nameOf(base->GetFormID()) : std::string("unknown");
}

// The game tells every sink about every move of items from one inventory to another.
class Sink final : public RE::BSTEventSink<RE::TESContainerChangedEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::TESContainerChangedEvent& e,
                                          RE::BSTEventSource<RE::TESContainerChangedEvent>*) override {
        if (!g_on.load(std::memory_order_relaxed) || !g_active.load(std::memory_order_relaxed))
            return RE::BSEventNotifyControl::kContinue;
        // Only between our own character and something else that holds items. A pick-up
        // from the ground or a drop has no second holder (the loose-object sync has those).
        const bool took = e.newContainerFormID == kPlayerRef && e.oldContainerFormID != 0;
        const bool put = e.oldContainerFormID == kPlayerRef && e.newContainerFormID != 0;
        if (took == put || e.itemCount <= 0 || !e.baseObjectFormID) return RE::BSEventNotifyControl::kContinue;
        const auto other = took ? e.oldContainerFormID : e.newContainerFormID;
        if (other == kPlayerRef) return RE::BSEventNotifyControl::kContinue;
        ++g_seen;
        // A holder the game created while playing has another id in every game.
        if (other >= 0xFF000000u) {
            ++g_skippedTemp;
            return RE::BSEventNotifyControl::kContinue;
        }
        std::scoped_lock lock(g_mtx);
        if (g_out.size() < 512) g_out.push_back({kNoPlayer, other, e.baseObjectFormID, took ? -e.itemCount : e.itemCount});
        return RE::BSEventNotifyControl::kContinue;
    }
};
Sink g_sink;

// Does it to our own container. False when it isn't loaded in our game right now.
bool doNow(const ContainerChange& c, bool late) {
    auto* form = RE::TESForm::GetFormByID(c.container);
    auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
    if (!ref || ref->IsDeleted()) return false;
    // The console wants an id that starts with a letter in quotes.
    const auto id = std::format("{:08X}", c.container);
    const auto target = (id[0] >= 'A') ? std::format("\"{}\"", id) : id;
    const int count = c.count < 0 ? -c.count : c.count;
    intro_skip::runConsole(std::format("{}.{} {:08X} {}", target, c.count < 0 ? "removeitem" : "additem", c.item, count));
    ++g_applied;
    g_late += late;
    if (g_logs < 300) {
        ++g_logs;
        LOG_I(Sync, "containers: {} {} {} x{} {} {:08X} ({}){}; done here too",
              c.player == kNoPlayer ? std::string("earlier in the session someone")
                                    : std::format("player {}", static_cast<int>(c.player)),
              c.count < 0 ? "took" : "put", nameOf(c.item), count, c.count < 0 ? "out of" : "into", c.container, nameOfRef(ref),
              late ? " (it has only now loaded in our game)" : "");
    }
    return true;
}

}  // namespace

void configure(const Settings& s) { g_on = s.syncContainers; }

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "containers: sync_containers 0; what players take from containers is not shared");
        return;
    }
    const auto id = RE::ID::TESContainerChangedEvent::GetEventSource;
    if (!crash_log::knowsId(id.id()) || !rtti::inGameImage(id.address())) {
        LOG_W(Sync, "containers: the Address Library has no container event (id {}); containers are NOT shared", id.id());
        g_on = false;
        return;
    }
    auto* source = RE::TESContainerChangedEvent::GetEventSource();
    if (!source) {
        LOG_W(Sync, "containers: the game gave no container event source; containers are NOT shared");
        g_on = false;
        return;
    }
    source->RegisterSink(&g_sink);
    LOG_I(Sync, "containers: watching what our character takes out of and puts into containers (sync_containers = 1)");
}

std::vector<ContainerChange> take() {
    g_active = true;
    std::vector<ContainerChange> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_out);
    g_sent += out.size();
    return out;
}

void apply(const ContainerChange& c) {
    if (!g_on || !c.container || !c.item || !c.count) return;
    ++g_got;
    if (doNow(c, false)) return;
    if (g_waitingCount >= 8000) return;
    g_waiting[c.container].push_back(c);
    ++g_waitingCount;
    if (g_logs < 300) {
        ++g_logs;
        LOG_I(Sync, "containers: {:08X} isn't loaded in our game; {} x{} of {} is kept for when it is", c.container,
              c.count < 0 ? "taking out" : "putting in", c.count < 0 ? -c.count : c.count, nameOf(c.item));
    }
}

void onFrame() {
    if (!g_on || !g_active) return;
    const auto now = clock::now();
    if (now - g_lookAt < std::chrono::seconds(2)) return;
    g_lookAt = now;
    for (auto it = g_waiting.begin(); it != g_waiting.end();) {
        auto* form = RE::TESForm::GetFormByID(it->first);
        if (!form || !form->As<RE::TESObjectREFR>()) {
            ++it;
            continue;
        }
        for (const auto& c : it->second) doNow(c, true);
        g_waitingCount -= (std::min)(g_waitingCount, it->second.size());
        it = g_waiting.erase(it);
    }
    if (now - g_summaryAt > std::chrono::seconds(30)) {
        g_summaryAt = now;
        LOG_D(Sync, "containers: so far {} moves between us and a container seen ({} sent, {} skipped because the holder was "
                    "created while playing); {} heard from others, {} done here ({} of them after the container loaded), {} "
                    "waiting for {} containers to load",
              g_seen.load(), g_sent.load(), g_skippedTemp.load(), g_got, g_applied, g_late, g_waitingCount, g_waiting.size());
    }
}

void clear() {
    g_active = false;
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

}  // namespace wp::plugin::containers
