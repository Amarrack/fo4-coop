#include "menu_pause.h"

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <cstdint>
#include <string>
#include <mutex>
#include <thread>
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
bool                     g_lockControls = true;
bool                     g_pipboy = true;
int                      g_pipboyDelayMs = 250;
std::chrono::steady_clock::time_point g_nextProbe{};
std::vector<std::string> g_names;
bool                     g_installed = false;
bool                     g_lastRunning = false;
// Menus we changed, by the bits we took off: put back when the session is over.
// Menus are created on more than one thread and our frame runs on another: g_keptLock.
std::unordered_map<RE::IMenu*, std::uint32_t> g_kept;
std::mutex                                     g_keptLock;
std::chrono::steady_clock::time_point          g_nextKeptSweep{};

// Movement, looking, attacks... are off while a menu that keeps the world running is open
// (Dec 20 test: in the Esc menu the character could still walk around).
RE::BSTSmartPointer<RE::BSInputEnableLayer> g_inputLayer;
bool                                        g_controlsLocked = false;  // as last asked for

// Pip-Boy state, written on the UI thread (open/close event, its ProcessMessage).
constexpr std::string_view kPipboy = "PipboyMenu";
std::atomic<std::uint32_t> g_pipGen{0};          // one per opening
std::atomic<bool>          g_pipOpen{false};     // between its open and close events
std::atomic<bool>          g_pipClosing{false};  // a hide message came: it closes as in the game
std::atomic<bool>          g_pipUnpaused{false}; // we took "pauses game" off the open Pip-Boy
std::chrono::steady_clock::time_point g_pipOpenedAt{};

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
        std::scoped_lock keptLock(g_keptLock);
        if (removed) g_kept[menu] = removed;  // put back if the game keeps it alive past the session
    }
    return menu;
}

template <std::size_t... I>
constexpr std::array<Create*, kSlots> makeWrappers(std::index_sequence<I...>) {
    return {&createWrapped<I>...};
}
constexpr auto kWrappers = makeWrappers(std::make_index_sequence<kSlots>{});

// A counted reference: the UI may close and free the menu on its own thread while we look.
RE::Scaleform::Ptr<RE::IMenu> aliveMenu(RE::UI* ui, const std::string& name) {
    const auto it = ui->menuMap.find(RE::BSFixedString(name.c_str()));
    return it != ui->menuMap.end() ? it->second.menu : RE::Scaleform::Ptr<RE::IMenu>{};
}

// Dec 20 third test: both games crashed when the Esc menu closed. PR 23 wrote "false" into
// PauseMenu::hideScreen3D at offset 0x261, the old-gen layout CommonLibF4 has. On game
// 1.11.240 the Esc menu holds more panels: offset 0x260 is one of its panel pointers
// (the switch itself is at 0x2B9, and is only set while a sub page hides the world), so the
// write broke that pointer and the menu's destructor jumped through it (Fallout4.exe+AD1BFD,
// ~PauseMenu). Nothing is written into the Esc menu any more; the probe only reads the UI.
void escMenuFrame(RE::UI* ui) {
    const auto now = std::chrono::steady_clock::now();
    if (now < g_nextProbe) return;
    g_nextProbe = now + std::chrono::seconds(1);
    auto* main = RE::Main::GetSingleton();
    LOG_I(Core,
          "menus: Esc menu open: UI menu mode {}, freeze frame backdrop {}, freeze frame pause {}; game in menu "
          "mode {}, drawing a menu backdrop {}, freeze time {}; controls locked {}",
          ui->menuMode, ui->freezeFrameMenuBG, ui->freezeFramePause, main ? int(main->inMenuMode) : -1,
          main ? int(main->renderingMenuBG) : -1, main ? int(main->freezeTime) : -1, g_controlsLocked ? 1 : 0);
}

// The game's own switch for a menu's "pauses game" flag while it is open (id 2284770 on
// 1.11.240, read from Fallout4.exe): it looks the menu up by name, flips the flag, moves
// UI::menuMode with it and sends the menu-mode events, so push and pop stay balanced.
void setMenuPauses(RE::UI* ui, std::string_view name, bool pauses) {
    using func_t = void(RE::UI*, const RE::BSFixedString&, bool);
    static REL::Relocation<func_t> func{ REL::ID(2284770) };
    const RE::BSFixedString menu(name);
    func(ui, menu, pauses);
}

void addUITask(std::function<void()> task) {
    if (auto* tasks = F4SE::GetTaskInterface()) tasks->AddUITask(std::move(task));
}

void lockControls(bool lock) {
    if (lock == g_controlsLocked) return;
    g_controlsLocked = lock;
    addUITask([lock] {
        auto* mgr = RE::BSInputEnableManager::GetSingleton();
        if (!mgr) return;
        if (!g_inputLayer) mgr->AllocateNewLayer(g_inputLayer, "WastelandParty menus run");
        if (!g_inputLayer) return;
        using F = RE::UserEvents::USER_EVENT_FLAG;
        const auto flags = static_cast<F>(
            static_cast<std::int32_t>(F::kMovement) | static_cast<std::int32_t>(F::kLooking) |
            static_cast<std::int32_t>(F::kActivate) | static_cast<std::int32_t>(F::kPOVSwitch) |
            static_cast<std::int32_t>(F::kFighting) | static_cast<std::int32_t>(F::kSneaking) |
            static_cast<std::int32_t>(F::kWheelZoom) | static_cast<std::int32_t>(F::kJumping) |
            static_cast<std::int32_t>(F::kVATS));
        mgr->EnableUserEvent(g_inputLayer->layerID, flags, !lock, RE::UserEvents::SENDER_ID::kMenu);
        LOG_I(Core, "menus: {} while a menu keeps the world running", lock ? "movement, looking and attacks off"
                                                                         : "controls back");
    });
}

// ---- Pip-Boy -------------------------------------------------------------------------
// Dec 20 tests: created without "pauses game", the Pip-Boy opened empty, could not be
// closed and left the blur and the cursor (its opening and closing are written for a
// paused game). Now it opens paused, as in the game; once it has been up for
// menus_run_pipboy_delay_ms the flag comes off through the game's own switch and the world
// runs (so a player who opens it mid-air falls instead of hanging there). When it is told to
// close, the flag goes back on first, so it closes exactly as in the game.

void pipboyUnpause(std::uint32_t gen) {
    if (gen != g_pipGen.load() || !g_pipOpen.load() || g_pipClosing.load() || g_pipUnpaused.load()) return;
    if (!inSession()) return;
    auto* ui = RE::UI::GetSingleton();
    if (!ui) return;
    {
        RE::BSAutoReadLock lock{ RE::UI::GetMenuMapRWLock() };
        const auto it = ui->menuMap.find(RE::BSFixedString(kPipboy));
        RE::Scaleform::Ptr<RE::IMenu> menu = it != ui->menuMap.end() ? it->second.menu : nullptr;
        if (!menu || !menu->OnStack() || !(menu->menuFlags.underlying() & 1u)) return;
    }
    setMenuPauses(ui, kPipboy, false);
    g_pipUnpaused = true;
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                           g_pipOpenedAt).count();
    LOG_I(Core, "menus: Pip-Boy is up ({} ms after it opened): the world runs behind it, UI menu mode {}", ms,
          ui->menuMode);
}

void pipboyRepause(const char* why) {
    if (!g_pipUnpaused.exchange(false)) return;
    if (auto* ui = RE::UI::GetSingleton()) {
        setMenuPauses(ui, kPipboy, true);
        LOG_I(Core, "menus: Pip-Boy pauses again ({}), UI menu mode {}", why, ui->menuMode);
    }
}

struct PipboyMessageHook {
    static RE::UI_MESSAGE_RESULTS thunk(RE::IMenu* self, RE::UIMessage& msg) {
        const auto type = msg.type.get();
        if (type == RE::UI_MESSAGE_TYPE::kHide || type == RE::UI_MESSAGE_TYPE::kForceHide) {
            g_pipClosing = true;
            pipboyRepause("it is closing");
        }
        return original(self, msg);
    }
    static inline REL::Relocation<decltype(thunk)> original;
};

class PipboyWatcher final : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent& e,
                                          RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
        if (!e.menuName.c_str() || std::string_view(e.menuName.c_str()) != kPipboy)
            return RE::BSEventNotifyControl::kContinue;
        if (e.opening) {
            const auto gen = ++g_pipGen;
            g_pipOpen = true;
            g_pipClosing = false;
            g_pipUnpaused = false;
            g_pipOpenedAt = std::chrono::steady_clock::now();
            if (g_pipboy && inSession()) {
                const int delay = g_pipboyDelayMs < 0 ? 0 : g_pipboyDelayMs;
                std::thread([gen, delay] {
                    std::this_thread::sleep_for(std::chrono::milliseconds(delay));
                    addUITask([gen] { pipboyUnpause(gen); });
                }).detach();
            }
        } else {
            g_pipOpen = false;
            if (g_pipUnpaused.exchange(false))
                LOG_W(Core, "menus: Pip-Boy closed without a hide message while the world ran behind it");
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};
PipboyWatcher g_pipWatcher;

void installPipboy() {
    if (!g_pipboy) {
        LOG_I(Core, "menus: PipboyMenu pauses the game (menus_run_pipboy = 0)");
        return;
    }
    REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE::PipboyMenu[0] };
    PipboyMessageHook::original = vtbl.write_vfunc(3, PipboyMessageHook::thunk);
    if (auto* ui = RE::UI::GetSingleton()) ui->RegisterSink<RE::MenuOpenCloseEvent>(&g_pipWatcher);
    LOG_I(Core, "menus: the Pip-Boy opens paused, then the world runs behind it after {} ms (menus_run_pipboy = 1)",
          g_pipboyDelayMs);
}

}  // namespace

void configure(const Settings& s) {
    g_enabled = s.menusRun;
    g_blur = s.menusRunBlur;
    g_lockControls = s.menusRunLockControls;
    g_pipboy = s.menusRun && s.menusRunPipboy;
    g_pipboyDelayMs = s.menusRunPipboyDelayMs;
    g_names.clear();
    for (const auto& n : s.menusRunList) {
        // The Pip-Boy is never created unpaused (it opened empty and got stuck): it has its
        // own path above, set by menus_run_pipboy.
        if (n == kPipboy) continue;
        g_names.push_back(n);
    }
}

void install() {
    if (g_installed) return;
    g_installed = true;
    installPipboy();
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

// Flags of a menu that is off the stack are changed on the UI thread only: the UI reads
// them on that thread when it pushes the menu, so a change can't land half way through.
void setKeptFlagsOnUIThread(std::size_t i, bool running) {
    addUITask([i, running] {
        auto* ui = RE::UI::GetSingleton();
        if (!ui || i >= g_used) return;
        RE::BSAutoReadLock lock{ RE::UI::GetMenuMapRWLock() };
        auto menu = aliveMenu(ui, g_slots[i].name);
        if (!menu || menu->OnStack()) return;
        std::scoped_lock keptLock(g_keptLock);
        auto kept = g_kept.find(menu.get());
        if (running) {
            if (kept == g_kept.end() && (menu->menuFlags.underlying() & bitsToClear())) {
                const auto removed = unpause(menu.get(), g_slots[i], "kept alive");
                if (removed) g_kept[menu.get()] = removed;
            }
        } else if (kept != g_kept.end()) {
            menu->menuFlags = static_cast<Flag>(menu->menuFlags.underlying() | kept->second);
            LOG_I(Core, "menus: {} pauses the game again (session over)", g_slots[i].name);
            g_kept.erase(kept);
        }
    });
}

void onFrame() {
    if (!g_installed) install();  // the first frame of play: every menu is registered by then
    const bool running = inSession();
    auto* ui = RE::UI::GetSingleton();
    if (!ui) return;
    if (running != g_lastRunning) {
        g_lastRunning = running;
        if (running)
            for (std::size_t i = 0; i < g_used; ++i) g_slots[i].reported = false;
        else
            addUITask([] { pipboyRepause("the session ended"); });
    }
    bool anyOpen = g_pipUnpaused.load();
    {
        RE::BSAutoReadLock lock{ RE::UI::GetMenuMapRWLock() };
        for (std::size_t i = 0; i < g_used; ++i) {
            auto& slot = g_slots[i];
            const auto menu = aliveMenu(ui, slot.name);
            const bool onStack = menu && menu->OnStack();
            // Proof for the log: this runs on frames of play only, so frames counted while the
            // menu is open mean the world went on behind it.
            if (onStack) {
                if (!slot.open) {
                    slot.open = true;
                    slot.openedAt = std::chrono::steady_clock::now();
                    slot.framesOpen = 0;
                    g_nextProbe = slot.openedAt;
                } else {
                    ++slot.framesOpen;
                }
                // Only a menu that really runs the world locks the controls: one opened before
                // the session started still pauses, as in the game.
                if (running && !(menu->menuFlags.underlying() & static_cast<std::uint32_t>(Flag::kPausesGame)))
                    anyOpen = true;
                if (running && slot.name == "PauseMenu") escMenuFrame(ui);
            } else if (slot.open) {
                slot.open = false;
                const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                    std::chrono::steady_clock::now() - slot.openedAt).count();
                if (running)
                    LOG_I(Core, "menus: {} was open {:.1f} s; the world ran {} frames behind it", slot.name,
                          ms / 1000.0, slot.framesOpen);
            }
            if (!menu || onStack) continue;
            bool kept;
            {
                std::scoped_lock keptLock(g_keptLock);
                kept = g_kept.contains(menu.get());
            }
            if ((running && !kept && (menu->menuFlags.underlying() & bitsToClear())) || (!running && kept))
                setKeptFlagsOnUIThread(i, running);
        }
    }
    lockControls(g_lockControls && running && anyOpen);
    const auto now = std::chrono::steady_clock::now();
    bool sweep;
    {
        std::scoped_lock keptLock(g_keptLock);
        sweep = !g_kept.empty() && now >= g_nextKeptSweep;
    }
    if (sweep) {
        g_nextKeptSweep = now + std::chrono::seconds(1);
        // One the game has freed is forgotten.
        addUITask([] {
            auto* ui = RE::UI::GetSingleton();
            if (!ui) return;
            RE::BSAutoReadLock lock{ RE::UI::GetMenuMapRWLock() };
            std::scoped_lock keptLock(g_keptLock);
            std::erase_if(g_kept, [&](const auto& e) {
                for (std::size_t i = 0; i < g_used; ++i)
                    if (aliveMenu(ui, g_slots[i].name).get() == e.first) return false;
                return true;
            });
        });
    }
}

}  // namespace wp::plugin::menu_pause
