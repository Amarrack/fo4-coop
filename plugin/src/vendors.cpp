#include "vendors.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <unordered_map>
#include <unordered_set>

#include "objects.h"

namespace wp::plugin::vendors {
namespace {

using clock = std::chrono::steady_clock;
constexpr std::uint32_t kCaps = 0x0000000F;

std::atomic<bool> g_on{true}, g_installed{false}, g_ready{false};
// Filled once by install(), read-only after g_ready.
std::unordered_map<const RE::TESFaction*, std::uint32_t> g_chestOf;
std::unordered_set<std::uint32_t>                        g_chests;

std::atomic<std::uint64_t> g_bought{0}, g_sold{0}, g_capsPaid{0}, g_capsGot{0};
std::uint64_t     g_loggedMoves = 0;
clock::time_point g_summaryAt{};
std::size_t       g_lastNear = 0;

}  // namespace

void configure(const Settings& s) { g_on = s.syncVendors; }

void install() {
    if (g_installed.exchange(true)) return;
    if (!g_on) {
        LOG_I(Sync, "vendors: sync_vendors 0; every player's game keeps its own vendor stock and caps");
        return;
    }
    auto* data = RE::TESDataHandler::GetSingleton();
    if (!data) {
        LOG_W(Sync, "vendors: the game gave no data handler; vendor stock is NOT shared");
        return;
    }
    for (auto* f : data->GetFormArray<RE::TESFaction>()) {
        if (!f) continue;
        auto* chest = f->vendorData.merchantContainer;
        if (!chest) continue;
        const auto id = chest->GetFormID();
        if (!id || id >= 0xFF000000u) continue;
        g_chestOf.emplace(f, id);
        g_chests.insert(id);
    }
    g_ready = true;
    LOG_I(Sync, "vendors: {} vendor factions keep their goods in {} chests; these are shared like the containers around the "
                "players (sync_vendors = 1)",
          g_chestOf.size(), g_chests.size());
}

bool isChest(std::uint32_t ref) { return g_ready.load(std::memory_order_acquire) && g_chests.count(ref) != 0; }

std::vector<RE::NiPointer<RE::TESObjectREFR>> chestsNear(float meters) {
    std::vector<RE::NiPointer<RE::TESObjectREFR>> out;
    if (!g_ready) return out;
    std::vector<std::uint32_t> ids;
    for (const auto& r : objects::nearbyLiving(meters)) {
        auto* actor = r->As<RE::Actor>();
        const auto* npc = actor ? actor->GetNPC() : nullptr;
        if (!npc) continue;
        for (const auto& rank : npc->factions) {
            if (!rank.faction || rank.rank < 0) continue;
            const auto it = g_chestOf.find(rank.faction);
            if (it != g_chestOf.end() && std::find(ids.begin(), ids.end(), it->second) == ids.end()) ids.push_back(it->second);
        }
    }
    for (const auto id : ids) {
        auto* form = RE::TESForm::GetFormByID(id);
        auto* ref = form ? form->As<RE::TESObjectREFR>() : nullptr;
        if (ref && !ref->IsDeleted() && out.size() < 64) out.emplace_back(ref);
    }
    g_lastNear = out.size();
    return out;
}

void noteTrade(std::uint32_t, std::uint32_t item, std::int32_t count) {
    const auto n = static_cast<std::uint64_t>(count < 0 ? -count : count);
    if (item == kCaps) (count < 0 ? g_capsGot : g_capsPaid) += n;
    else (count < 0 ? g_bought : g_sold) += n;
}

void onFrame() {
    if (!g_ready) return;
    const auto now = clock::now();
    if (now - g_summaryAt < std::chrono::seconds(30)) return;
    g_summaryAt = now;
    const auto moves = g_bought.load() + g_sold.load() + g_capsPaid.load() + g_capsGot.load();
    if (moves == g_loggedMoves) return;
    g_loggedMoves = moves;
    LOG_I(Sync, "vendors: so far our character bought {} items and sold {}, paid {} caps and was paid {} (each told to the "
                "others as it happened); {} vendor chests near the players at the last look",
          g_bought.load(), g_sold.load(), g_capsPaid.load(), g_capsGot.load(), g_lastNear);
}

}  // namespace wp::plugin::vendors
