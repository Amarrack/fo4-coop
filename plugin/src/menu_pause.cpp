#include "menu_pause.h"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "coop_service.h"
#include "diag.h"

namespace wp::plugin::menu_pause {
namespace {

using Flag = RE::UI_MENU_FLAGS;
using Create = RE::UIMenuEntry::Create_t;

constexpr std::size_t kSlots = 32;

struct Slot {
    std::string name;
    Create*     original = nullptr;
    bool        reported = false;  // the "menus:" line was written in this session
    bool        open = false;      // on the stack at the last frame we saw
    std::chrono::steady_clock::time_point openedAt{};
    std::uint32_t framesOpen = 0;  // our frames that ran while it was open: the world went on
};

std::array<Slot, kSlots> g_slots;
std::size_t              g_used = 0;
std::atomic<bool>        g_enabled{true};
bool                     g_blur = true;
std::vector<std::string> g_names;
bool                     g_installed = false;
bool                     g_lastRunning = false;
// Menus we changed, by the bits we took off: put back when the session is over.
std::unordered_map<RE::IMenu*, std::uint32_t> g_kept;

std::uint32_t bitsToClear() {
    std::uint32_t bits = static_cast<std::uint32_t>(Flag::kPausesGame) |
                         static_cast<std::uint32_t>(Flag::kFreezeFrameBackground) |
                         static_cast<std::uint32_t>(Flag::kFreezeFramePause);
    if (!g_blur) bits |= static_cast<std::uint32_t>(Flag::kUsesBlurredBackground);
    return bits;
}

bool inSession() { return g_enabled.load() && CoopService::get().running(); }

// Takes the pause bits off a menu that is not on the stack. Returns the bits it removed.
std::uint32_t unpause(RE::IMenu* menu, Slot& slot, const char* how) {
    const std::uint32_t before = menu->menuFlags.underlying();
    const std::uint32_t removed = before & bitsToClear();
    if (removed) menu->menuFlags = static_cast<Flag>(before & ~removed);
    if (!slot.reported) {
        slot.reported = true;
        LOG_I(Core, "menus: {} keeps the world running ({}, flags {:#x} -> {:#x})", slot.name, how, before,
              menu->menuFlags.underlying());
    }
    return removed;
}

template <std::size_t I>
RE::IMenu* createWrapped(const RE::UIMessage& msg) {
    auto& slot = g_slots[I];
    RE::IMenu* menu = slot.original ? slot.original(msg) : nullptr;
    // The UI pushes the new menu after this returns: the flags it counts are the ones set here.
    if (menu && inSession()) {
        const auto removed = unpause(menu, slot, "created");
        if (removed) g_kept[menu] = removed;  // put back if the game keeps it alive past the session
    }
    return menu;
}

template <std::size_t... I>
constexpr std::array<Create*, kSlots> makeWrappers(std::index_sequence<I...>) {
    return {&createWrapped<I>...};
}
constexpr auto kWrappers = makeWrappers(std::make_index_sequence<kSlots>{});

RE::IMenu* aliveMenu(RE::UI* ui, const std::string& name) {
    const auto it = ui->menuMap.find(RE::BSFixedString(name.c_str()));
    return it != ui->menuMap.end() ? it->second.menu.get() : nullptr;
}

}  // namespace

void configure(const Settings& s) {
    g_enabled = s.menusRun;
    g_blur = s.menusRunBlur;
    g_names.clear();
    for (const auto& n : s.menusRunList) {
        // Dec 20 test: with the world running the Pip-Boy showed an empty screen, stayed half
        // open and left the blur and the cursor behind. It pauses unless asked for by name.
        if (n == "PipboyMenu" && !s.menusRunPipboy) {
            LOG_I(Core, "menus: PipboyMenu still pauses the game (menus_run_pipboy = 0)");
            continue;
        }
        g_names.push_back(n);
    }
}

void install() {
    if (g_installed) return;
    g_installed = true;
    auto* ui = RE::UI::GetSingleton();
    if (!ui) {
        LOG_W(Core, "menus: no UI yet, menus will pause the game as usual");
        return;
    }
    RE::BSAutoWriteLock lock{ RE::UI::GetMenuMapRWLock() };
    std::string missing;
    for (const auto& name : g_names) {
        if (g_used >= kSlots) {
            LOG_W(Core, "menus: more than {} menus listed, {} and later ones are left alone", kSlots, name);
            break;
        }
        const auto it = ui->menuMap.find(RE::BSFixedString(name.c_str()));
        if (it == ui->menuMap.end() || !it->second.create) {
            missing += (missing.empty() ? "" : ", ") + name;
            continue;
        }
        auto& slot = g_slots[g_used];
        slot.name = name;
        slot.original = it->second.create;
        it->second.create = kWrappers[g_used];
        ++g_used;
    }
    LOG_I(Core, "menus: {} menus will keep the world running in a session (menus_run = {}){}{}", g_used,
          g_enabled.load() ? 1 : 0, missing.empty() ? "" : "; not in the game's menu table: ", missing);
}

void onFrame() {
    if (!g_installed) install();  // the first frame of play: every menu is registered by then
    if (g_used == 0) return;
    const bool running = inSession();
    auto* ui = RE::UI::GetSingleton();
    if (!ui) return;
    if (running != g_lastRunning) {
        g_lastRunning = running;
        if (running)
            for (std::size_t i = 0; i < g_used; ++i) g_slots[i].reported = false;
    }
    // Menus the game keeps alive between openings: set them while they are off the stack.
    RE::BSAutoReadLock lock{ RE::UI::GetMenuMapRWLock() };
    for (std::size_t i = 0; i < g_used; ++i) {
        auto& slot = g_slots[i];
        RE::IMenu* menu = aliveMenu(ui, slot.name);
        const bool onStack = menu && menu->OnStack();
        // Proof for the log: this runs on frames of play only, so frames counted while the
        // menu is open mean the world went on behind it.
        if (onStack && !slot.open) {
            slot.open = true;
            slot.openedAt = std::chrono::steady_clock::now();
            slot.framesOpen = 0;
        } else if (onStack) {
            ++slot.framesOpen;
        } else if (slot.open) {
            slot.open = false;
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                                   slot.openedAt).count();
            if (running)
                LOG_I(Core, "menus: {} was open {:.1f} s; the world ran {} frames behind it", slot.name, ms / 1000.0,
                      slot.framesOpen);
        }
        if (!menu || onStack) continue;
        auto kept = g_kept.find(menu);
        if (running) {
            if (kept == g_kept.end() && (menu->menuFlags.underlying() & bitsToClear())) {
                const auto removed = unpause(menu, g_slots[i], "kept alive");
                if (removed) g_kept[menu] = removed;
            }
        } else if (kept != g_kept.end()) {
            menu->menuFlags = static_cast<Flag>(menu->menuFlags.underlying() | kept->second);
            LOG_I(Core, "menus: {} pauses the game again (session over)", g_slots[i].name);
            g_kept.erase(kept);
        }
    }
    if (!g_kept.empty()) {
        // A menu on the stack waits for the next frame; one the game has freed is forgotten.
        std::erase_if(g_kept, [&](const auto& e) {
            for (std::size_t i = 0; i < g_used; ++i)
                if (aliveMenu(ui, g_slots[i].name) == e.first) return false;
            return true;
        });
    }
}

}  // namespace wp::plugin::menu_pause
