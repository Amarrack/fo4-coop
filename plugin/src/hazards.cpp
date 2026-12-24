#include "hazards.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "objects.h"
#include "puppets.h"

namespace wp::plugin::hazards {
namespace {

using clock = std::chrono::steady_clock;
constexpr float kScanMeters = 60.f;
constexpr float kUnitsPerMeter = 70.f;
constexpr float kShowUnits = 120.f * kUnitsPerMeter;  // further than this from us, a told hazard is not placed
constexpr float kNewSeconds = 2.5f;                   // older when first seen: it was there before we looked
constexpr float kMinReach = 160.f;                    // two of one record closer than this are the same one
constexpr int   kMaxToldPerSecond = 12;
constexpr int   kMaxPlacedPerSecond = 12;

std::atomic<bool> g_on{true}, g_host{false};

// ---- what our game has (game thread) ----
struct Known {
    std::uint32_t     base = 0;
    RE::NiPoint3      pos{};
    float             radius = 0.f;
    clock::time_point until{};
    PlayerId          toldBy = kNoPlayer;  // another game told us of it (ours or theirs), else kNoPlayer
    bool              placedHere = false;  // this mod put it there
};
std::unordered_map<std::uint32_t, Known> g_known;  // by our reference id
// What another game told us and we found already burning here, or could not place: no
// reference of ours to hang it on, but the place still counts as "theirs".
std::vector<Known> g_heard;
clock::time_point  g_scanAt{}, g_summaryAt{}, g_budgetAt{};
int                g_toldBudget = kMaxToldPerSecond, g_placeBudget = kMaxPlacedPerSecond;
std::uint16_t      g_nextNumber = 1;
int                g_logs = 0;
std::uint64_t      g_told = 0, g_heardCount = 0, g_placed = 0, g_alreadyHere = 0, g_refused = 0, g_elsewhere = 0;

// ---- what the session thread sends ----
std::mutex               g_outMtx;
std::vector<HazardSpawn> g_out;  // under g_outMtx

std::mutex               g_debugMtx;
std::vector<std::string> g_debug;  // under g_debugMtx

float dist(const RE::NiPoint3& a, const RE::NiPoint3& b) {
    return std::sqrt((a.x - b.x) * (a.x - b.x) + (a.y - b.y) * (a.y - b.y) + (a.z - b.z) * (a.z - b.z));
}

std::string nameOf(std::uint32_t base) {
    auto* form = RE::TESForm::GetFormByID(base);
    if (!form) return std::format("{:08X}", base);
    const auto name = RE::TESFullName::GetFullName(*form);
    return name.empty() ? std::format("{:08X}", base) : std::format("{:08X} '{}'", base, name);
}

RE::Hazard* asHazard(RE::TESObjectREFR* ref) {
    return ref && ref->Is(RE::ENUM_FORM_ID::kPHZD) ? static_cast<RE::Hazard*>(ref) : nullptr;
}

float reachOf(float radius) { return (std::max)(radius, kMinReach) + 60.f; }

// Did another game tell us of this record at this place a moment ago?
bool heardNear(std::uint32_t base, const RE::NiPoint3& pos, clock::time_point now) {
    for (const auto& h : g_heard)
        if (h.base == base && now < h.until && dist(h.pos, pos) <= reachOf(h.radius)) return true;
    for (const auto& [ref, k] : g_known)
        if (k.toldBy != kNoPlayer && k.base == base && now < k.until && dist(k.pos, pos) <= reachOf(k.radius)) return true;
    return false;
}

void refill(clock::time_point now) {
    if (now - g_budgetAt < std::chrono::seconds(1)) return;
    g_budgetAt = now;
    g_toldBudget = kMaxToldPerSecond;
    g_placeBudget = kMaxPlacedPerSecond;
}

void scan(clock::time_point now) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;
    const auto area = areaOf(player);
    for (const auto& r : objects::nearbyHazards(kScanMeters)) {
        auto* hz = asHazard(r.get());
        if (!hz) continue;
        const auto id = hz->GetFormID();
        if (id < 0xFF000000u) continue;  // built into the world: every game has it
        if (g_known.contains(id)) continue;
        auto* base = hz->GetObjectReference();
        const auto baseId = base ? base->GetFormID() : (hz->hazard ? hz->hazard->GetFormID() : 0u);
        if (!baseId) continue;
        Known k;
        k.base = baseId;
        k.pos = hz->GetPosition();
        k.radius = std::isfinite(hz->radius) && hz->radius > 0.f && hz->radius < 20000.f ? hz->radius : 0.f;
        const float age = std::isfinite(hz->age) ? hz->age : 0.f;
        const float life = std::isfinite(hz->lifetime) ? hz->lifetime : 0.f;
        const float left = life > 0.f ? (std::max)(0.f, life - age) : 0.f;
        // Kept on our books a while after it is gone from the world, so its id (the game
        // hands ids out again) is not taken for a new fire at once.
        k.until = now + std::chrono::milliseconds(static_cast<int>((std::min)(left > 0.f ? left : 30.f, 600.f) * 1000.f));
        const bool fresh = age <= kNewSeconds;
        const bool theirs = heardNear(baseId, k.pos, now);
        if (theirs) k.toldBy = kHostPlayer;  // someone's: who exactly does not matter here
        g_known.emplace(id, k);
        if (!fresh || theirs) {
            if (g_logs++ < 60)
                LOG_D(Sync, "hazards: {:08X} ({}) at ({:.0f}, {:.0f}, {:.0f}) is {}; not told", id, nameOf(baseId), k.pos.x,
                      k.pos.y, k.pos.z, theirs ? "the one another game told us of" : "not new (we came upon it)");
            continue;
        }
        if (g_toldBudget <= 0) continue;
        --g_toldBudget;
        HazardSpawn h;
        h.number = g_nextNumber++;
        if (!g_nextNumber) g_nextNumber = 1;
        h.base = baseId;
        h.area = area;
        h.pos = {k.pos.x, k.pos.y, k.pos.z};
        h.radius = k.radius;
        h.lifetime = left;
        ++g_told;
        if (g_logs++ < 120) {
            const auto owner = hz->ownerActor.get();
            LOG_I(Sync, "hazards: {:08X} ({}) appeared at ({:.0f}, {:.0f}, {:.0f}), radius {:.0f}, {:.1f} s left, made by {}; told "
                        "to the others as number {}",
                  id, nameOf(baseId), k.pos.x, k.pos.y, k.pos.z, k.radius, left,
                  owner ? std::format("{:08X}", owner->GetFormID()) : std::string("nobody"), h.number);
        }
        std::scoped_lock lock(g_outMtx);
        if (g_out.size() < 64) g_out.push_back(h);
    }
}

}  // namespace

void configure(const Settings& s) { g_on = s.syncHazards; }
void setHost(bool weHost) { g_host = weHost; }

void onFrame() {
    if (!g_on) return;
    const auto now = clock::now();
    refill(now);
    if (now - g_scanAt >= std::chrono::milliseconds(200)) {
        g_scanAt = now;
        std::erase_if(g_known, [&](const auto& e) { return now >= e.second.until + std::chrono::seconds(5); });
        std::erase_if(g_heard, [&](const Known& k) { return now >= k.until; });
        scan(now);
    }
    if (now - g_summaryAt >= std::chrono::seconds(30)) {
        g_summaryAt = now;
        const auto line = std::format("hazards: {} of ours told, {} heard of ({} placed here, {} already here, {} elsewhere, "
                                      "{} the engine would not make); {} on our books now",
                                      g_told, g_heardCount, g_placed, g_alreadyHere, g_elsewhere, g_refused, g_known.size());
        if (g_told || g_heardCount) LOG_D(Sync, "{}", line);
        std::scoped_lock lock(g_debugMtx);
        g_debug = {line};
    }
}

std::vector<HazardSpawn> take() {
    std::scoped_lock lock(g_outMtx);
    return std::exchange(g_out, {});
}

void apply(const HazardSpawn& h) {
    if (!g_on) return;
    ++g_heardCount;
    const auto now = clock::now();
    refill(now);
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;
    const RE::NiPoint3 pos{h.pos.x, h.pos.y, h.pos.z};
    auto* form = RE::TESForm::GetFormByID(h.base);
    auto* record = form ? form->As<RE::BGSHazard>() : nullptr;
    if (!record) {
        ++g_refused;
        LOG_W(Sync, "hazards: player {} told of {:08X}, which is no hazard record in our game; nothing placed",
              static_cast<int>(h.player), h.base);
        return;
    }
    if (areaOf(player) != h.area || dist(player->GetPosition(), pos) > kShowUnits) {
        ++g_elsewhere;
        return;  // another building, or too far off to be loaded here
    }
    const float recordLife = std::isfinite(record->data.lifetime) && record->data.lifetime > 0.f ? record->data.lifetime : 0.f;
    const float radius = h.radius > 0.f ? h.radius : record->data.radius;
    const float left = h.lifetime > 0.f ? h.lifetime : recordLife;
    Known k;
    k.base = h.base;
    k.pos = pos;
    k.radius = radius;
    k.toldBy = h.player;
    k.until = now + std::chrono::milliseconds(static_cast<int>((std::min)(left > 0.f ? left : 30.f, 600.f) * 1000.f));
    // Do we have it already? Ours (the copied explosion laid it, or our own game made the
    // same) or one placed for an earlier telling.
    for (const auto& r : objects::nearbyHazards(kScanMeters * 2.f + 20.f)) {
        auto* hz = asHazard(r.get());
        if (!hz) continue;
        auto* base = hz->GetObjectReference();
        if (!base || base->GetFormID() != h.base || dist(hz->GetPosition(), pos) > reachOf(radius)) continue;
        ++g_alreadyHere;
        if (auto it = g_known.find(hz->GetFormID()); it != g_known.end()) it->second.toldBy = h.player;
        g_heard.push_back(k);
        if (g_logs++ < 120)
            LOG_D(Sync, "hazards: player {}'s {} at ({:.0f}, {:.0f}, {:.0f}): we have it already ({:08X}); nothing placed",
                  static_cast<int>(h.player), nameOf(h.base), pos.x, pos.y, pos.z, hz->GetFormID());
        return;
    }
    if (g_placeBudget <= 0) {
        g_heard.push_back(k);
        return;
    }
    --g_placeBudget;
    const auto id = placeObjectAt(h.base, pos, RE::NiPoint3{});
    auto* made = id ? RE::TESForm::GetFormByID(id) : nullptr;
    auto* hz = asHazard(made ? made->As<RE::TESObjectREFR>() : nullptr);
    if (!hz) {
        ++g_refused;
        g_heard.push_back(k);
        LOG_W(Sync, "hazards: player {}'s {} at ({:.0f}, {:.0f}, {:.0f}): the engine made {} from the record; not shown here",
              static_cast<int>(h.player), nameOf(h.base), pos.x, pos.y, pos.z,
              id ? std::format("{:08X}, which is no hazard", id) : std::string("nothing"));
        return;
    }
    // The time it has left where it was made, so both go out together.
    if (h.lifetime > 0.f && std::isfinite(hz->age)) hz->lifetime = hz->age + h.lifetime;
    if (h.radius > 0.f && !(hz->radius > 0.f)) hz->radius = h.radius;
    k.placedHere = true;
    g_known[id] = k;
    ++g_placed;
    if (g_logs++ < 120)
        LOG_I(Sync, "hazards: player {}'s {} placed at ({:.0f}, {:.0f}, {:.0f}) as {:08X}: radius {:.0f}, {:.1f} s left",
              static_cast<int>(h.player), nameOf(h.base), pos.x, pos.y, pos.z, id, radius, left);
}

bool inOthersHazard(RE::Actor* actor) {
    if (!actor || !g_on || !g_host) return false;
    const auto now = clock::now();
    const auto p = actor->GetPosition();
    const auto inside = [&](const Known& k) {
        return k.toldBy != kNoPlayer && k.toldBy != kHostPlayer && now < k.until &&
               dist(k.pos, p) <= (std::max)(k.radius, kMinReach);
    };
    for (const auto& [ref, k] : g_known)
        if (inside(k)) return true;
    return std::any_of(g_heard.begin(), g_heard.end(), inside);
}

void clear() {
    g_known.clear();
    g_heard.clear();
    std::scoped_lock lock(g_outMtx);
    g_out.clear();
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_debugMtx);
    return g_debug;
}

}  // namespace wp::plugin::hazards
