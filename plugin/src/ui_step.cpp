#include "ui_step.h"

#include <atomic>
#include <cstring>

#include "diag.h"

namespace wp::plugin::ui_step {
namespace {

std::atomic<bool>          g_ready{false};
std::atomic<bool>          g_defer{false};
std::atomic<bool>          g_owed{false};
std::atomic<std::uint64_t> g_onHelper{0};
std::atomic<std::uint64_t> g_afterWorld{0};

// Ids of game 1.11.240 (Address Library), all read from Fallout4.exe.
constexpr std::uint64_t kIdUITask = 2227547;        // the helper thread's UI task
constexpr std::uint64_t kIdMainFrame = 2228917;     // the main thread's frame function
constexpr std::ptrdiff_t kAfterWaitCall = 0xD1B;    // in it: the call right after the wait for the helper
constexpr std::uint64_t kIdAfterWaitTarget = 2267988;
constexpr std::uint64_t kIdHelperState = 2227535;   // bool(int): 1 -> "is the helper in its world step?"
constexpr std::uint64_t kIdLoadingFlag = 4796319;   // byte: the UI task does nothing while set
constexpr std::uint64_t kIdInputSource = 4801677;   // pointer: where the frame's input events are
constexpr std::uint64_t kIdReceiverA = 4796375;     // pointers: the three takers of input events,
constexpr std::uint64_t kIdReceiverB = 4803837;     //   in the game's order; the last one is the UI
constexpr std::uint64_t kIdUI = 4796314;
constexpr std::uint64_t kIdSendInput = 2268421;     // void(source, receiver)
constexpr std::uint64_t kIdPipboyManager = 4799238; // pointer
constexpr std::uint64_t kIdPipboyUpdate = 2225467;  // void(PipboyManager*)
constexpr std::uint64_t kIdUIStepA = 2219799;       // void()
constexpr std::uint64_t kIdUIStepB = 2284754;       // void(UI*)
constexpr std::uint64_t kIdUIStepC = 2284755;       // void(UI*)
constexpr std::uint64_t kIdThreadEvent = 2269152;   // void(int): the task says it is done

template <class T>
T* at(std::uint64_t id) {
    return reinterpret_cast<T*>(REL::ID(id).address());
}

// The game's UI task without its last line, call for call (Fallout4.exe + BD54F0).
void runUI() {
    static const auto* loading = at<const std::uint8_t>(kIdLoadingFlag);
    if (*loading) return;
    static const auto sendInput = reinterpret_cast<void (*)(void*, void*)>(REL::ID(kIdSendInput).address());
    static const auto pipboyUpdate = reinterpret_cast<void (*)(void*)>(REL::ID(kIdPipboyUpdate).address());
    static const auto stepA = reinterpret_cast<void (*)()>(REL::ID(kIdUIStepA).address());
    static const auto stepB = reinterpret_cast<void (*)(void*)>(REL::ID(kIdUIStepB).address());
    static const auto stepC = reinterpret_cast<void (*)(void*)>(REL::ID(kIdUIStepC).address());
    static auto** source = at<void*>(kIdInputSource);
    static auto** receiverA = at<void*>(kIdReceiverA);
    static auto** receiverB = at<void*>(kIdReceiverB);
    static auto** ui = at<void*>(kIdUI);
    static auto** pipboy = at<void*>(kIdPipboyManager);
    sendInput(*source, *receiverA);
    sendInput(*source, *receiverB);
    sendInput(*source, *ui);
    pipboyUpdate(*pipboy);
    stepA();
    stepB(*ui);
    stepC(*ui);
}

// Helper thread: stands in for the game's UI task.
void uiTask() {
    if (g_defer.load()) {
        g_owed = true;
    } else {
        runUI();
        ++g_onHelper;
    }
    static const auto threadEvent = reinterpret_cast<void (*)(int)>(REL::ID(kIdThreadEvent).address());
    threadEvent(1);
}

// Main thread, right after it has waited for the helper: the place where a paused game
// does its UI work.
using AfterWait = std::uintptr_t(std::uintptr_t, std::uintptr_t, std::uintptr_t, std::uintptr_t);
AfterWait* g_afterWaitOriginal = nullptr;

std::uintptr_t afterWait(std::uintptr_t a, std::uintptr_t b, std::uintptr_t c, std::uintptr_t d) {
    const auto result = g_afterWaitOriginal(a, b, c, d);
    if (g_owed.exchange(false)) {
        runUI();
        ++g_afterWorld;
    }
    return result;
}

bool bytesAre(std::uintptr_t address, std::initializer_list<std::uint8_t> expect) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(address);
    std::size_t i = 0;
    for (const auto b : expect)
        if (p[i++] != b) return false;
    return true;
}

}  // namespace

void install(bool enabled, std::uint32_t gameVersionPacked) {
    if (!enabled) {
        LOG_I(Core, "ui step: off (menus_run_ui_after_world = 0); the Pip-Boy pauses the game as usual");
        return;
    }
    if (gameVersionPacked != REL::Version(1, 11, 240, 0).pack()) {
        LOG_W(Core, "ui step: the hooks are known for game 1.11.240 only; left out, the Pip-Boy pauses the game as "
                    "usual");
        return;
    }
    const auto task = REL::ID(kIdUITask).address();
    const auto site = REL::ID(kIdMainFrame).address() + kAfterWaitCall;
    // sub rsp, 28h / cmp byte ptr [rip + ...], 0
    const bool taskKnown = bytesAre(task, {0x48, 0x83, 0xEC, 0x28, 0x80, 0x3D});
    // call ... / test bl, bl / jne
    bool siteKnown = bytesAre(site, {0xE8}) && bytesAre(site + 5, {0x84, 0xDB, 0x75});
    if (siteKnown) {
        std::int32_t rel = 0;
        std::memcpy(&rel, reinterpret_cast<const void*>(site + 1), sizeof(rel));
        siteKnown = site + 5 + rel == REL::ID(kIdAfterWaitTarget).address();
    }
    auto& trampoline = REL::GetTrampoline();
    constexpr std::size_t kNeeded = 2 * 14;  // two far jumps
    if (!taskKnown || !siteKnown || trampoline.free_size() < kNeeded) {
        LOG_W(Core, "ui step: hooks left out (UI task as expected: {}, main thread call as expected: {}, room for "
                    "the jumps: {} of {} bytes); the Pip-Boy pauses the game as usual",
              taskKnown, siteKnown, trampoline.free_size(), kNeeded);
        return;
    }
    g_afterWaitOriginal = reinterpret_cast<AfterWait*>(trampoline.write_call<5>(site, &afterWait));
    trampoline.write_jmp<5>(task, &uiTask);
    g_ready = true;
    LOG_I(Core, "ui step: hooks in (UI task at {:#x}, main thread call at {:#x}); while a menu keeps the world "
                "running, the menus run on the main thread after the world's step",
          REL::ID(kIdUITask).offset(), REL::ID(kIdMainFrame).offset() + kAfterWaitCall);
}

bool ready() { return g_ready.load(); }

void setDeferred(bool on) { g_defer = on && g_ready.load(); }

bool deferred() { return g_defer.load(); }

bool helperRunning() {
    if (!g_ready.load()) return false;
    static const auto state = reinterpret_cast<bool (*)(int)>(REL::ID(kIdHelperState).address());
    return state(1);
}

Counts counts() { return {g_onHelper.load(), g_afterWorld.load()}; }

}  // namespace wp::plugin::ui_step
