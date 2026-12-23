#include "crafting.h"
#include "diag.h"

#include <atomic>
#include <chrono>
#include <format>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "load_watch.h"

namespace wp::plugin::crafting {
namespace {

using clock = std::chrono::steady_clock;
using std::chrono::milliseconds;
using std::chrono::seconds;

constexpr auto  kLook = milliseconds(300);
constexpr float kMade = 0.f, kModified = 1.f;

std::atomic<bool> g_on{true}, g_notice{true}, g_active{false}, g_installed{false};
std::mutex              g_mtx;  // g_out
std::vector<StoryEvent> g_out;

// Game thread only.
struct Has {
    std::int64_t  count = 0;
    std::uint64_t parts = 0;   // weapons and armor: a sum over the parts of every one we carry
    bool          gear = false;
};
std::map<std::uint32_t, Has> g_before;
bool              g_open = false, g_cooking = false, g_wasOpen = false;
clock::time_point g_lookAt{}, g_summaryAt{};
std::uint64_t     g_madeTold = 0, g_modifiedTold = 0, g_heard = 0;
int               g_logs = 0;

bool logNow() {
    if (g_logs >= 300) return false;
    ++g_logs;
    return true;
}

std::string nameOf(std::uint32_t formId) {
    auto* form = RE::TESForm::GetFormByID(formId);
    const auto name = form ? RE::TESFullName::GetFullName(*form) : std::string_view{};
    return name.empty() ? std::format("{:08X}", formId) : std::string(name);
}

// What our own character carries: how many of each item, and for weapons and armor a sum
// that changes when the parts on any of them change.
bool readOwn(std::map<std::uint32_t, Has>& out) {
    out.clear();
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* inv = player ? player->inventoryList : nullptr;
    if (!inv) return false;
    RE::BSAutoReadLock lock(inv->rwLock);
    for (auto& item : inv->data) {
        auto* obj = item.object;
        if (!obj) continue;
        const auto id = obj->GetFormID();
        if (id >= 0xFF000000u) continue;  // made while playing: another id in every game
        const auto type = obj->GetFormType();
        auto&      h = out[id];
        h.gear = type == RE::ENUM_FORM_ID::kWEAP || type == RE::ENUM_FORM_ID::kARMO;
        int stacks = 0;
        for (auto* st = item.stackData.get(); st && stacks < 4096; st = st->nextStack.get(), ++stacks) {
            if (!(st->count > 0)) continue;
            h.count += st->count;
            if (!h.gear || !st->extra) continue;
            if (auto* mods = st->extra->GetByType<RE::BGSObjectInstanceExtra>())
                for (const auto& m : mods->GetIndexData())
                    if (!m.disabled) h.parts += static_cast<std::uint64_t>(m.objectID) * 2654435761ull * st->count;
        }
    }
    return true;
}

void tell(std::uint32_t item, std::uint32_t count, float what) {
    {
        std::scoped_lock lock(g_mtx);
        if (g_out.size() < 128) g_out.push_back({kNoPlayer, StoryKind::Made, item, count, what});
    }
    if (what == kMade) ++g_madeTold;
    else ++g_modifiedTold;
    if (logNow())
        LOG_I(Sync, "crafting: our player {} {} x {} ({:08X}) at a station; the others are told",
              what == kMade ? "made" : "changed the parts of", count, nameOf(item), item);
}

// While a crafting menu is up: what our character carries now against a moment ago.
void look() {
    std::map<std::uint32_t, Has> now;
    if (!readOwn(now)) return;
    if (!g_wasOpen) {
        g_before = std::move(now);
        return;
    }
    int told = 0;
    for (const auto& [id, h] : now) {
        if (told >= 12) break;
        const auto it = g_before.find(id);
        const std::int64_t had = it == g_before.end() ? 0 : it->second.count;
        if (h.count > had) {
            // At a stove or a chem bench whatever there is more of was made. At a weapon or
            // armor bench scrapping hands back components and taking a part off hands back
            // the part: only a whole new weapon or piece of armor counts as made there.
            if (g_cooking || h.gear) {
                tell(id, static_cast<std::uint32_t>(h.count - had), kMade);
                ++told;
            }
        } else if (h.gear && h.count == had && it != g_before.end() && h.parts != it->second.parts) {
            tell(id, 1, kModified);
            ++told;
        }
    }
    g_before = std::move(now);
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncCrafting;
    g_notice = s.craftNotice;
}

void install() {
    if (g_installed.exchange(true)) return;
    LOG_I(Sync, "crafting: sync_crafting {}: {}", g_on.load() ? 1 : 0,
          g_on.load() ? "what our player makes or modifies at a station is told to the others; a guest's crafting takes its "
                        "components out of the host's workbench (workshop_materials)"
                      : "crafting is each player's own business");
}

bool menuOpen() { return g_on && g_open; }

std::vector<StoryEvent> take() {
    g_active = true;
    std::vector<StoryEvent> out;
    std::scoped_lock        lock(g_mtx);
    out.swap(g_out);
    return out;
}

void apply(const StoryEvent& e, const std::string& who) {
    if (!g_on || e.kind != StoryKind::Made) return;
    ++g_heard;
    const auto name = nameOf(e.a);
    const auto text = e.value == kModified ? std::format("{} modified {}", who, name)
                      : e.b > 1            ? std::format("{} made {} {}", who, e.b, name)
                                           : std::format("{} made {}", who, name);
    if (g_notice) RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true);
    if (logNow()) LOG_I(Sync, "crafting: {} ({:08X}){}", text, e.a, g_notice.load() ? "" : "; not shown (craft_notice 0)");
}

void onFrame() {
    if (!g_on || !g_active) {
        g_open = false;
        return;
    }
    const auto now = clock::now();
    if (now - g_lookAt < kLook) return;
    g_lookAt = now;
    auto* ui = RE::UI::GetSingleton();
    g_cooking = ui && ui->GetMenuOpen("CookingMenu");
    g_open = !load_watch::loading() && ui && (g_cooking || ui->GetMenuOpen("ExamineMenu"));
    if (g_open) {
        look();
    } else if (g_wasOpen) {
        // The last thing made as the menu closed.
        look();
        g_before.clear();
    }
    g_wasOpen = g_open;
    if (now - g_summaryAt >= seconds(30)) {
        g_summaryAt = now;
        if (g_madeTold || g_modifiedTold || g_heard)
            LOG_I(Sync, "crafting: so far {} things made and {} modified by our player told, {} heard from the others",
                  g_madeTold, g_modifiedTold, g_heard);
    }
}

void clear() {
    g_active = false;
    g_open = g_wasOpen = false;
    g_before.clear();
    std::scoped_lock lock(g_mtx);
    g_out.clear();
}

}  // namespace wp::plugin::crafting
