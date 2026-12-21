#include "menu_pause.h"

#include <array>
#include <atomic>
#include <chrono>
#include <functional>
#include <cstdint>
#include <string>
#include <mutex>
#include <set>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "coop_service.h"
#include "diag.h"
#include "ui_step.h"

#ifndef WIN32_LEAN_AND_MEAN
#    define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#    define NOMINMAX
#endif
#include <windows.h>
#ifdef ERROR
#    undef ERROR
#endif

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

// Dec 21 test: the Pip-Boy went live 260 ms after it opened and then took no keys or clicks
// at all until the session ended (it paused again then and worked at once). What stopped
// its input is not proven, so the Pip-Boy now (1) waits until its opening animation is done
// before the world runs and (2) watches that keys pressed while the world runs really reach
// it. If they don't, first the controls lock comes off; if they still don't, it pauses
// again as in the game. What worked is kept for the rest of the session.
//
// Read from Fallout4.exe 1.11.240: PipboyManager + 0x1C6 is set by PlayPipboyOpenAnim
// (id 2225444) and cleared by OnPipboyOpened (id 2225450); while it, + 0x1C7 or the lower
// reason at + 0x1A8 is set, PipboyMenu::ShouldHandleEvent (vtable 2, slot 1) and the
// game's Pip-Boy key handler refuse input. That ShouldHandleEvent also refuses while the
// byte at + 0x248 of its input-user part (menu + 0x258) is set or id 2227535(1) says so.
enum PipStep : int {
    kPipLive = 0,        // the world runs, controls locked as for the other menus
    kPipLiveUnlocked,    // the world runs, our controls lock is off for the Pip-Boy
    kPipPaused,          // gave up: the Pip-Boy pauses as in the game
};
std::atomic<int>           g_pipStep{kPipLive};       // this opening
std::atomic<int>           g_pipSessionStep{kPipLive}; // where the session's last check ended
std::atomic<std::uint32_t> g_pipButtonsSeen{0};    // button events the Pip-Boy was asked about
std::atomic<std::uint32_t> g_pipButtonsTaken{0};   // ... and said yes to
std::atomic<std::uint32_t> g_pipRefusedOpening{0}; // refusals, by reason, for the log
std::atomic<std::uint32_t> g_pipRefusedHelper{0};  // ... because the game's helper thread was in its world step
std::atomic<std::uint32_t> g_pipRefusedOther{0};
bool                       g_pipKeyWasDown = false;
bool                       g_pipCheckPending = false;
std::uint32_t              g_pipSeenAtPress = 0;
std::uint32_t              g_pipTakenAtPress = 0;
std::chrono::steady_clock::time_point g_pipCheckAt{};
std::chrono::steady_clock::time_point g_pipNextStatus{};
constexpr auto kPipOpenWaitMax = std::chrono::seconds(3);
constexpr auto kPipKeyCheck = std::chrono::milliseconds(400);

// Which menus are open, from the UI's open and close events (UI thread), for the "our game
// stood still" line: the events arrive while the game is paused too.
std::mutex            g_openLock;
std::set<std::string> g_openMenus;        // open now
std::set<std::string> g_closedSinceFrame; // closed since our last frame
std::chrono::steady_clock::time_point g_lastFrameAt{};
int                   g_uiAfterWorld = 1;       // 1 = for the live Pip-Boy, 2 = for every running menu
bool                  g_inBackground = true;
RE::Setting*          g_alwaysActive = nullptr;
bool                  g_alwaysActiveWas = false;
bool                  g_alwaysActiveSet = false;
std::atomic<bool>     g_pipCloseAsked{false};   // this opening: we asked it to close (our character went down)

struct PipboyState {
    bool opening = false;   // open animation not done
    bool closing = false;   // + 0x1C7
    int  lowered = 0;       // + 0x1A8 (book, perk chart, inspect)
    bool known = false;
};

PipboyState pipboyState() {
    PipboyState st;
    auto* mgr = RE::PipboyManager::GetSingleton();
    if (!mgr) return st;
    const auto* raw = reinterpret_cast<const std::uint8_t*>(mgr);
    st.opening = raw[0x1C6] != 0;
    st.closing = raw[0x1C7] != 0;
    st.lowered = *reinterpret_cast<const std::int32_t*>(raw + 0x1A8);
    st.known = true;
    return st;
}

const char* pipStepName(int step) {
    switch (step) {
    case kPipLive: return "world running, controls locked";
    case kPipLiveUnlocked: return "world running, controls lock off";
    default: return "paused as in the game";
    }
}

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
Scaleform::Ptr<RE::IMenu> aliveMenu(RE::UI* ui, const std::string& name) {
    const auto it = ui->menuMap.find(RE::BSFixedString(name.c_str()));
    return it != ui->menuMap.end() ? it->second.menu : Scaleform::Ptr<RE::IMenu>{};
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

void schedulePipboyUnpause(std::uint32_t gen, int delayMs);

void pipboyUnpause(std::uint32_t gen) {
    if (gen != g_pipGen.load() || !g_pipOpen.load() || g_pipClosing.load() || g_pipUnpaused.load()) return;
    if (!inSession() || g_pipStep.load() == kPipPaused) return;
    auto* ui = RE::UI::GetSingleton();
    if (!ui) return;
    {
        RE::BSAutoReadLock lock{ RE::UI::GetMenuMapRWLock() };
        const auto it = ui->menuMap.find(RE::BSFixedString(kPipboy));
        Scaleform::Ptr<RE::IMenu> menu = it != ui->menuMap.end() ? it->second.menu : nullptr;
        if (!menu || !menu->OnStack() || !(menu->menuFlags.underlying() & 1u)) return;
    }
    const auto waited = std::chrono::steady_clock::now() - g_pipOpenedAt;
    const auto st = pipboyState();
    if (st.known && (st.opening || st.closing || st.lowered)) {
        // Still raising (or busy): the world starts once it is fully up.
        if (waited < kPipOpenWaitMax) {
            schedulePipboyUnpause(gen, 50);
            return;
        }
        LOG_W(Core, "menus: Pip-Boy still not fully open after 3 s (opening {}, closing {}, lowered {}): it stays "
              "paused this time", st.opening, st.closing, st.lowered);
        return;
    }
    // From the next frame on the menus run on the main thread, after the world's step: the
    // Pip-Boy neither advances nor takes input while the game's helper thread runs (ui_step.h).
    ui_step::setDeferred(true);
    setMenuPauses(ui, kPipboy, false);
    g_pipUnpaused = true;
    g_pipNextStatus = std::chrono::steady_clock::now() + std::chrono::seconds(1);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(waited).count();
    LOG_I(Core, "menus: Pip-Boy is up ({} ms after it opened, open animation done): the world runs behind it, UI "
          "menu mode {}, {}", ms, ui->menuMode, pipStepName(g_pipStep.load()));
}

void schedulePipboyUnpause(std::uint32_t gen, int delayMs) {
    std::thread([gen, delayMs] {
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
        addUITask([gen] { pipboyUnpause(gen); });
    }).detach();
}

bool pipboyRepause(const char* why) {
    if (!g_pipUnpaused.exchange(false)) return false;
    if (auto* ui = RE::UI::GetSingleton()) {
        setMenuPauses(ui, kPipboy, true);
        LOG_I(Core, "menus: Pip-Boy pauses again ({}), UI menu mode {}", why, ui->menuMode);
    }
    return true;
}

// Dec 21 evening test: a weapon equipped from the live Pip-Boy played its draw animation at
// once (the world runs), which took the arm down. The game then told the Pip-Boy to close;
// its closing animation "PipboyClose" was refused by the animation graph (the arm was no
// longer up), so the "closed" event the menu waits for never came: the menu stayed, paused,
// with only its button bar on screen, and nothing could be done.
//
// So a Pip-Boy that was live when it was told to close is checked: still open two seconds
// later, it is closed the way the game closes it without an animation (clear the failed
// close, PlayPipboyCloseAnim(true)); still open after that, the game's own "the Pip-Boy has
// closed" handler is called. The game is paused then, so this runs from a timer through a
// UI task, as the unpause does.
void scheduleCloseCheck(std::uint32_t gen, int stage, int delayMs);

void pipboyCloseCheck(std::uint32_t gen, int stage) {
    if (gen != g_pipGen.load() || !g_pipOpen.load()) return;  // it closed by itself
    auto* mgr = RE::PipboyManager::GetSingleton();
    if (!mgr) return;
    const auto st = pipboyState();
    if (stage == 1) {
        LOG_W(Core, "menus: the Pip-Boy was told to close 2 s ago and is still open (opening {}, closing {}, "
                    "lowered {}): its closing animation did not run. Closing it without the animation",
              st.opening, st.closing, st.lowered);
        mgr->OnPipboyCloseAnimFailed();
        mgr->PlayPipboyCloseAnim(true);
        scheduleCloseCheck(gen, 2, 1500);
    } else if (stage == 2) {
        LOG_W(Core, "menus: the Pip-Boy is still open (opening {}, closing {}, lowered {}): calling the game's "
                    "\"Pip-Boy has closed\" step",
              st.opening, st.closing, st.lowered);
        mgr->OnPipboyClosed();
        scheduleCloseCheck(gen, 3, 1500);
    } else {
        LOG_E(Core, "menus: the Pip-Boy could not be closed (opening {}, closing {}, lowered {}); the live Pip-Boy "
                    "is off for the rest of this session",
              st.opening, st.closing, st.lowered);
        g_pipSessionStep = kPipPaused;
    }
}

void scheduleCloseCheck(std::uint32_t gen, int stage, int delayMs) {
    std::thread([gen, stage, delayMs] {
        std::this_thread::sleep_for(std::chrono::milliseconds(delayMs));
        addUITask([gen, stage] { pipboyCloseCheck(gen, stage); });
    }).detach();
}

struct PipboyMessageHook {
    static RE::UI_MESSAGE_RESULTS thunk(RE::IMenu* self, RE::UIMessage& msg) {
        const auto type = msg.type.get();
        if (type == RE::UI_MESSAGE_TYPE::kHide || type == RE::UI_MESSAGE_TYPE::kForceHide) {
            const bool wasClosing = g_pipClosing.exchange(true);
            if (pipboyRepause("it is closing") && !wasClosing) scheduleCloseCheck(g_pipGen.load(), 1, 2000);
        }
        return original(self, msg);
    }
    static inline REL::Relocation<decltype(thunk)> original;
};

// The Pip-Boy's own "do you want this input?" (its input-user part, vtable 2 slot 1): counts
// the button events that reach it, so the check in onFrame can tell whether keys get there.
struct PipboyInputHook {
    static bool thunk(RE::BSInputEventUser* self, const RE::InputEvent* e) {
        const bool take = original(self, e);
        if (e && e->eventType.get() == RE::INPUT_EVENT_TYPE::kButton && g_pipUnpaused.load()) {
            ++g_pipButtonsSeen;
            if (take) {
                ++g_pipButtonsTaken;
            } else {
                const auto st = pipboyState();
                if (st.opening || st.closing || st.lowered) ++g_pipRefusedOpening;
                else if (ui_step::helperRunning()) ++g_pipRefusedHelper;
                else ++g_pipRefusedOther;
            }
        }
        return take;
    }
    static inline REL::Relocation<decltype(thunk)> original;
};

class PipboyWatcher final : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent& e,
                                          RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
        if (!e.menuName.c_str()) return RE::BSEventNotifyControl::kContinue;
        {
            std::scoped_lock lock(g_openLock);
            if (e.opening) {
                g_openMenus.emplace(e.menuName.c_str());
            } else {
                g_openMenus.erase(e.menuName.c_str());
                if (g_closedSinceFrame.size() < 32) g_closedSinceFrame.emplace(e.menuName.c_str());
            }
        }
        if (std::string_view(e.menuName.c_str()) != kPipboy) return RE::BSEventNotifyControl::kContinue;
        if (e.opening) {
            g_pipCloseAsked = false;
            const auto gen = ++g_pipGen;
            g_pipOpen = true;
            g_pipClosing = false;
            g_pipUnpaused = false;
            g_pipOpenedAt = std::chrono::steady_clock::now();
            g_pipStep = g_pipSessionStep.load();
            if (g_pipboy && inSession() && g_pipSessionStep.load() != kPipPaused)
                schedulePipboyUnpause(gen, g_pipboyDelayMs < 0 ? 0 : g_pipboyDelayMs);
        } else {
            g_pipOpen = false;
            if (g_pipUnpaused.exchange(false))
                LOG_W(Core, "menus: Pip-Boy closed without a hide message while the world ran behind it");
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};
PipboyWatcher g_pipWatcher;

bool gameHasFocus() {
    DWORD pid = 0;
    if (HWND w = GetForegroundWindow()) GetWindowThreadProcessId(w, &pid);
    return pid == GetCurrentProcessId();
}

// Keys and buttons the Pip-Boy answers to on keyboard and mouse.
bool pipboyKeyDown() {
    static constexpr int keys[] = {VK_TAB, VK_RETURN, VK_LBUTTON, VK_RBUTTON, VK_LEFT, VK_RIGHT, VK_UP,
                                   VK_DOWN, 'W', 'A', 'S', 'D', 'Q', 'E', 'R', 'T', 'X', 'C', 'F'};
    for (int k : keys)
        if (GetAsyncKeyState(k) & 0x8000) return true;
    return false;
}

// Game thread, every frame of a session. A key pressed while the Pip-Boy runs live must
// reach it within kPipKeyCheck; otherwise go one step towards the game's own paused Pip-Boy.
void pipboyInputCheck(bool menuOnTop) {
    const auto now = std::chrono::steady_clock::now();
    // A menu over the Pip-Boy (Esc menu, a book, a message) takes the keys instead: no check.
    if (!g_pipUnpaused.load() || g_pipClosing.load() || menuOnTop || pipboyState().lowered) {
        g_pipCheckPending = false;
        g_pipKeyWasDown = false;
        return;
    }
    if (now >= g_pipNextStatus) {
        g_pipNextStatus = now + std::chrono::seconds(2);
        const auto st = pipboyState();
        const auto steps = ui_step::counts();
        LOG_I(Core, "menus: Pip-Boy live: {}; button events that reached it {} (taken {}, refused while opening/"
              "lowered {}, refused because the menus ran beside the world {}, refused otherwise {}); opening {}, "
              "closing {}, lowered {}; menu steps after the world {} (beside it {})",
              pipStepName(g_pipStep.load()), g_pipButtonsSeen.load(), g_pipButtonsTaken.load(),
              g_pipRefusedOpening.load(), g_pipRefusedHelper.load(), g_pipRefusedOther.load(), st.opening,
              st.closing, st.lowered, steps.afterWorld, steps.onHelper);
    }
    const bool down = gameHasFocus() && pipboyKeyDown();
    if (down && !g_pipKeyWasDown && !g_pipCheckPending) {
        g_pipCheckPending = true;
        g_pipSeenAtPress = g_pipButtonsSeen.load();
        g_pipTakenAtPress = g_pipButtonsTaken.load();
        g_pipCheckAt = now + kPipKeyCheck;
    }
    g_pipKeyWasDown = down;
    if (!g_pipCheckPending || now < g_pipCheckAt) return;
    g_pipCheckPending = false;
    const auto seen = g_pipButtonsSeen.load() - g_pipSeenAtPress;
    const auto taken = g_pipButtonsTaken.load() - g_pipTakenAtPress;
    if (taken > 0) {
        if (g_pipSessionStep.load() != g_pipStep.load()) {
            g_pipSessionStep = g_pipStep.load();
            LOG_I(Core, "menus: Pip-Boy takes keys with the {}; kept for this session",
                  pipStepName(g_pipSessionStep.load()));
        }
        return;
    }
    const int step = g_pipStep.load();
    if (step == kPipLive && g_lockControls) {
        g_pipStep = kPipLiveUnlocked;
        LOG_W(Core, "menus: a key was pressed but the live Pip-Boy did not take it ({} button events reached it): "
              "taking the controls lock off for the Pip-Boy", seen);
        return;
    }
    g_pipStep = kPipPaused;
    g_pipSessionStep = kPipPaused;
    LOG_W(Core, "menus: a key was pressed but the live Pip-Boy did not take it ({} button events reached it, "
          "controls lock off): it pauses as in the game for the rest of this session", seen);
    addUITask([] { pipboyRepause("it did not take keys while the world ran"); });
}

// The menu watcher is wanted with or without a live Pip-Boy (the "stood still" line).
void installWatcher() {
    if (auto* ui = RE::UI::GetSingleton()) ui->RegisterSink<RE::MenuOpenCloseEvent>(&g_pipWatcher);
}

void installPipboy() {
    if (!g_pipboy) {
        LOG_I(Core, "menus: PipboyMenu pauses the game (menus_run_pipboy = 0)");
        return;
    }
    if (!ui_step::ready()) {
        // Without the hooks the live Pip-Boy shows nothing new and takes no keys (Dec 20 and
        // Dec 21 tests): it is not tried.
        g_pipboy = false;
        LOG_W(Core, "menus: PipboyMenu pauses the game: the menus can't be run after the world's step here (see "
                    "the \"ui step:\" line at the top of the log)");
        return;
    }
    REL::Relocation<std::uintptr_t> vtbl{ RE::VTABLE::PipboyMenu[0] };
    PipboyMessageHook::original = vtbl.write_vfunc(3, PipboyMessageHook::thunk);
    REL::Relocation<std::uintptr_t> inputVtbl{ RE::VTABLE::PipboyMenu[1] };
    PipboyInputHook::original = inputVtbl.write_vfunc(1, PipboyInputHook::thunk);
    LOG_I(Core, "menus: the Pip-Boy opens paused, then the world runs behind it after {} ms (menus_run_pipboy = 1)",
          g_pipboyDelayMs);
}

// In a session the game keeps running while its window is not in front (alt-tab, a click
// on the other screen): otherwise that player's world stands still for everyone, the same as
// a menu that pauses. It is the game's own setting bAlwaysActive, which its main loop reads
// on every pass (Fallout4.exe + C31561), so it can be switched while the game runs.
void runInBackground(bool session) {
    if (!g_inBackground) return;
    if (session) {
        if (!g_alwaysActive) g_alwaysActive = RE::GetINISetting("bAlwaysActive:General");
        if (!g_alwaysActive || g_alwaysActive->GetType() != RE::Setting::SETTING_TYPE::kBinary) {
            LOG_W(Core, "menus: the game's bAlwaysActive setting was not found; the game still stops while its "
                        "window is not in front");
            g_alwaysActive = nullptr;
            return;
        }
        g_alwaysActiveWas = g_alwaysActive->GetBinary();
        g_alwaysActive->SetBinary(true);
        g_alwaysActiveSet = true;
        LOG_I(Core, "menus: the game keeps running while its window is not in front, for this session "
                    "(bAlwaysActive was {})", g_alwaysActiveWas ? 1 : 0);
    } else if (g_alwaysActiveSet && g_alwaysActive) {
        g_alwaysActive->SetBinary(g_alwaysActiveWas);
        g_alwaysActiveSet = false;
        LOG_I(Core, "menus: bAlwaysActive back to {} (session over)", g_alwaysActiveWas ? 1 : 0);
    }
}

// Game thread, every frame. When more than a second passed since our last frame in a
// session, the world stood still for the other players too: say what was open.
void stoodStillReport(RE::UI* ui, bool running) {
    const auto now = std::chrono::steady_clock::now();
    const auto last = std::exchange(g_lastFrameAt, now);
    const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(now - last).count();
    std::set<std::string> open, closed;
    {
        std::scoped_lock lock(g_openLock);
        if (!running || last == std::chrono::steady_clock::time_point{} || ms < 1000) {
            g_closedSinceFrame.clear();
            return;
        }
        open = g_openMenus;
        closed.swap(g_closedSinceFrame);
    }
    std::string list;
    const auto add = [&](const std::string& name, const char* note) {
        if (name == "HUDMenu" || name == "CursorMenu" || name == "FaderMenu") return;
        list += (list.empty() ? "" : ", ") + name + note;
    };
    {
        RE::BSAutoReadLock lock{ RE::UI::GetMenuMapRWLock() };
        for (const auto& name : open) {
            const auto menu = aliveMenu(ui, name);
            const bool pauses = menu && (menu->menuFlags.underlying() & static_cast<std::uint32_t>(Flag::kPausesGame));
            add(name, pauses ? " (open, pauses)" : " (open)");
        }
    }
    for (const auto& name : closed)
        if (!open.contains(name)) add(name, " (closed since)");
    LOG_W(Core, "menus: our game stood still for {:.1f} s; the other players' copies of our enemies waited. Menus "
                "around then: {}; our window is in front now: {}",
          ms / 1000.0, list.empty() ? "none (a loading screen, or the window was not in front)" : list,
          gameHasFocus() ? "yes" : "no");
}

// Our character went down or died with the live Pip-Boy up: it is told to close, as a hit
// that knocks the arm away would in the paused game's rules.
void closePipboyWhenDown() {
    if (!g_pipUnpaused.load() || g_pipClosing.load() || g_pipCloseAsked.load()) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || static_cast<unsigned>(player->lifeState) == 0) return;
    g_pipCloseAsked = true;
    if (auto* queue = RE::UIMessageQueue::GetSingleton())
        queue->AddMessage(RE::BSFixedString(kPipboy), RE::UI_MESSAGE_TYPE::kHide);
    LOG_I(Core, "menus: our character went down (life state {}) with the Pip-Boy up: asked it to close",
          static_cast<unsigned>(player->lifeState));
}

}  // namespace

void configure(const Settings& s) {
    g_enabled = s.menusRun;
    g_blur = s.menusRunBlur;
    g_lockControls = s.menusRunLockControls;
    g_pipboy = s.menusRun && s.menusRunPipboy;
    g_pipboyDelayMs = s.menusRunPipboyDelayMs;
    g_uiAfterWorld = s.menusRunUIAfterWorld;
    g_inBackground = s.menusRun && s.menusRunInBackground;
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
    installWatcher();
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
    stoodStillReport(ui, running && g_lastRunning);
    if (running != g_lastRunning) {
        g_lastRunning = running;
        runInBackground(running);
        g_pipSessionStep = kPipLive;  // every session tries the live Pip-Boy again
        if (running)
            for (std::size_t i = 0; i < g_used; ++i) g_slots[i].reported = false;
        else
            addUITask([] { pipboyRepause("the session ended"); });
    }
    bool menuOverPipboy = false;
    bool anyOpen = g_pipUnpaused.load() && g_pipStep.load() == kPipLive;
    bool otherLive = false;  // a listed menu is open and keeps the world running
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
                    anyOpen = otherLive = true;
                if (running && slot.name == "PauseMenu") escMenuFrame(ui);
                menuOverPipboy = true;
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
    // While the Pip-Boy runs live (or, with menus_run_ui_after_world = 2, any of these menus),
    // the menus' step comes after the world's step instead of beside it (ui_step.h).
    ui_step::setDeferred(running && ((g_uiAfterWorld >= 1 && g_pipUnpaused.load()) ||
                                     (g_uiAfterWorld >= 2 && otherLive)));
    if (running) {
        closePipboyWhenDown();
        pipboyInputCheck(menuOverPipboy);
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
