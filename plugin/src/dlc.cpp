#include "dlc.h"

#include <array>
#include <bit>
#include <cstring>
#include <format>

#include "diag.h"

namespace wp::plugin::dlc {
namespace {

constexpr std::uint32_t kCommonwealth = 0x0000003C;
constexpr std::uint32_t kMainWorkbench = 0x000C1AEB;   // WorkshopWorkbench (Fallout4.esm)

struct Local {
    Dlc           dlc;
    std::uint32_t id;
};
// Worldspaces.
constexpr Local kFarHarborWorlds[] = {
    {Dlc::FarHarbor, 0x000B0F},   // DLC03FarHarbor (the Island)
    {Dlc::FarHarbor, 0x004EA4},   // DLC03VRWorldspace (DiMA's memories)
};
constexpr Local kNukaWorlds[] = {
    {Dlc::NukaWorld, 0x00290F},   // NukaWorld
    {Dlc::NukaWorld, 0x052931},   // NukaWorldAmphitheater
    {Dlc::NukaWorld, 0x053C58},   // NukaWorldMarket
};
// Settlement workbenches the DLC place from records of their own.
constexpr Local kWorkbenches[] = {
    {Dlc::Automatron, 0x010222},        // DLC01WorkshopWorkbench (the Mechanist's Lair)
    {Dlc::FarHarbor, 0x023A96},         // DLC03WorkshopWorkbench (Longfellow's Cabin, Dalton Farm, Echo Lake, Visitor's Center)
    {Dlc::VaultTecWorkshop, 0x000819},  // DLC06WorkshopWorkbench (Vault 88)
    {Dlc::NukaWorld, 0x047DFA},         // DLC04WorkshopWorkbench (Nuka-World Red Rocket)
    {Dlc::NukaWorld, 0x00BE55},         // DLC04WorkshopWorkbenchNukaWorld
};
// Where everyone first sets foot: the spot the game puts a fast traveller at.
constexpr Local kFarHarborArrival = {Dlc::FarHarbor, 0x005C7C};   // travel marker of FarHarborMapMarkerREF (the town's dock)
constexpr Local kNukaArrival = {Dlc::NukaWorld, 0x00B8E6};        // DLC04NukaStationMapMarkerHeadingRef (Nuka-Station)

LoadOrder g_order;
std::uint8_t g_mask = 0;
std::array<int, kDlcCount> g_index{};   // the DLC's number in our load order, -1 = not loaded
bool g_read = false;

std::uint32_t resolve(const Local& l) { return form(l.dlc, l.id); }

}  // namespace

void dataLoaded() {
    g_order.plugins.clear();
    g_index.fill(-1);
    auto* dh = RE::TESDataHandler::GetSingleton();
    if (!dh) return;
    for (auto* f : dh->compiledFileCollection.files)
        if (f) g_order.add(f->GetCompileIndex(), false, f->GetFilename());
    for (auto* f : dh->compiledFileCollection.smallFiles)
        if (f) g_order.add(f->GetSmallFileCompileIndex(), true, f->GetFilename());
    g_mask = dlcMask(g_order);
    for (const auto& p : g_order.plugins) {
        if (p.light) continue;
        for (std::size_t i = 0; i < kDlcCount; ++i)
            if (_stricmp(p.name.c_str(), dlcFile(static_cast<Dlc>(i))) == 0) g_index[i] = p.index;
    }
    g_read = true;
    std::string where;
    for (std::size_t i = 0; i < kDlcCount; ++i)
        if (g_index[i] >= 0) where += std::format("{}{} [{:02X}]", where.empty() ? "" : ", ", dlcName(static_cast<Dlc>(i)), g_index[i]);
    LOG_I(Core, "dlc: {} of {} official DLC loaded: {}", std::popcount(static_cast<unsigned>(g_mask)), kDlcCount,
          where.empty() ? "none" : where);
    // The records this file names, looked up once so a wrong id shows in the first log.
    auto check = [](const char* what, const Local& l, RE::ENUM_FORM_ID type) {
        if (!has(l.dlc)) return;
        const auto id = resolve(l);
        auto* f = RE::TESForm::GetFormByID(id);
        if (!f) LOG_W(Core, "dlc: {} {:08X} ({} {:06X}) is not in our game", what, id, dlcFile(l.dlc), l.id);
        else if (!f->Is(type))
            LOG_W(Core, "dlc: {} {:08X} is a record of type {}, not the expected {}", what, id,
                  static_cast<unsigned>(f->GetFormType()), static_cast<unsigned>(type));
        else LOG_D(Core, "dlc: {} is {:08X}", what, id);
    };
    for (const auto& w : kFarHarborWorlds) check("Far Harbor world", w, RE::ENUM_FORM_ID::kWRLD);
    for (const auto& w : kNukaWorlds) check("Nuka-World world", w, RE::ENUM_FORM_ID::kWRLD);
    for (const auto& b : kWorkbenches) check("workbench record", b, RE::ENUM_FORM_ID::kCONT);
    // The arrival markers are references: they are only in memory once a save is loaded
    // (party_life looks them up when it needs them and says so when one is missing).
}

const LoadOrder& loadOrder() { return g_order; }
std::uint8_t     mask() { return g_mask; }
bool has(Dlc d) { return d < Dlc::Count && g_index[static_cast<std::size_t>(d)] >= 0; }

std::uint32_t form(Dlc d, std::uint32_t localId) {
    if (!has(d)) return 0;
    return (static_cast<std::uint32_t>(g_index[static_cast<std::size_t>(d)]) << 24) | (localId & 0x00FFFFFFu);
}

Region regionOfWorld(std::uint32_t worldForm) {
    if (!worldForm || worldForm == kCommonwealth) return Region::Commonwealth;
    if (worldForm == kMissingForm) return Region::Unknown;
    for (const auto& w : kFarHarborWorlds)
        if (worldForm == resolve(w)) return Region::FarHarbor;
    for (const auto& w : kNukaWorlds)
        if (worldForm == resolve(w)) return Region::NukaWorld;
    // The main game's small worlds (Diamond City, Goodneighbor, Sanctuary before the war).
    return (worldForm >> 24) == 0 ? Region::Commonwealth : Region::Unknown;
}

const char* regionName(Region r) {
    switch (r) {
        case Region::Commonwealth: return "the Commonwealth";
        case Region::FarHarbor: return "Far Harbor";
        case Region::NukaWorld: return "Nuka-World";
        default: return "another world";
    }
}

std::string areaLabel(std::uint32_t area) {
    if (area == kMissingForm) return "a DLC area you don't have";
    for (const auto& w : kFarHarborWorlds)
        if (area && area == resolve(w)) return "Far Harbor";
    for (const auto& w : kNukaWorlds)
        if (area && area == resolve(w)) return "Nuka-World";
    return {};
}

bool isWorkbenchBase(std::uint32_t baseForm) {
    if (baseForm == kMainWorkbench) return true;
    for (const auto& b : kWorkbenches)
        if (baseForm && baseForm == resolve(b)) return true;
    return false;
}

std::uint32_t arrivalPlace(Region r) {
    switch (r) {
        case Region::FarHarbor: return resolve(kFarHarborArrival);
        case Region::NukaWorld: return resolve(kNukaArrival);
        default: return 0;
    }
}

}  // namespace wp::plugin::dlc
