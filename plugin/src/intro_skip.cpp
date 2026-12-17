#include "intro_skip.h"

#include <atomic>
#include <chrono>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <sstream>

#include "diag.h"
#include "main_thread.h"
#include "puppets.h"
#include "screen_fx.h"
#include "settings.h"

namespace wp::plugin::intro_skip {
namespace {

constexpr std::uint32_t kMQ101 = 0x0001ED86;  // War Never Changes (pre-war and Vault 111)
constexpr std::uint32_t kMQ102 = 0x0001CC2A;  // Out of Time (from waking in the vault)

enum class Step { Off, WaitLooks, WaitSpecial, Running, WaitLoad, Done };

std::atomic<Step> g_step = Step::Off;
bool g_enabled = true;
bool g_showSpecial = true;
std::vector<std::string> g_commands;

// Commands still to run, and when the next may run (after a "wait").
std::mutex g_queueMtx;
std::deque<std::string> g_queue;
std::chrono::steady_clock::time_point g_nextAt{};
std::chrono::steady_clock::time_point g_arrivedAt{};  // when our character was first seen standing in Sanctuary
const RE::TESObjectCELL* g_startCell = nullptr;       // the pre-war bathroom the skip starts in

std::string trim(std::string s) {
    const auto a = s.find_first_not_of(" \t");
    const auto b = s.find_last_not_of(" \t");
    return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

RE::BSTSmartPointer<RE::BSScript::IVirtualMachine> vm() {
    auto* game = RE::GameVM::GetSingleton();
    return game ? game->GetVM() : nullptr;
}

RE::TESQuest* quest(std::uint32_t id) { return RE::TESForm::GetFormByID<RE::TESQuest>(id); }

void logQuest(const char* when, std::uint32_t id) {
    auto* q = quest(id);
    if (!q) {
        LOG_W(Core, "intro skip {}: quest {:08X} not found", when, id);
        return;
    }
    std::ostringstream objectives;
    int shown = 0;
    for (auto* o : q->objectives) {
        if (!o) continue;
        const char* text = o->displayText.data();
        objectives << (shown++ ? "; " : "") << o->index << "=" << static_cast<int>(o->state) << " '"
                   << (text ? text : "") << "'";
    }
    LOG_I(Core, "intro skip {}: {} ({:08X}) stage {}, objectives [{}]", when, q->formEditorID.c_str(), id,
          q->currentStage, objectives.str());
}

void fade(bool out) {
    // Game.FadeOutGame(abFadingOut, abBlackFade, afSecsBeforeFade, afFadeDuration, abStayFaded)
    if (auto v = vm())
        v->DispatchStaticCall("Game", "FadeOutGame", RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{}, out,
                              true, 0.0f, 1.0f, out);
}

void showSpecial() {
    LOG_I(Core, "intro skip: opening the S.P.E.C.I.A.L. menu");
    if (auto v = vm())
        v->DispatchStaticCall("Game", "ShowSPECIALMenu", RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{});
}

void startSkip() {
    g_step = Step::Running;
    LOG_I(Core, "intro skip: character created; skipping to Sanctuary ({} commands)", g_commands.size());
    logQuest("before", kMQ101);
    logQuest("before", kMQ102);
    if (auto* player = RE::PlayerCharacter::GetSingleton()) g_startCell = player->parentCell;
    g_arrivedAt = {};
    fade(true);
    std::scoped_lock lock(g_queueMtx);
    g_queue.assign(g_commands.begin(), g_commands.end());
    g_nextAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(1200);  // let the fade finish
}

// The last step, once our character stands in Sanctuary. It used to wait for the loading
// screen to close, but the wait only began on the first frame after the loading screen,
// so it ran at the next load or never (first Steam test, Dec 16: the friend's character
// kept the pre-war walk for the whole session, and nothing cleaned up the screen).
void finish() {
    g_step = Step::Done;
    fade(false);
    logQuest("in Sanctuary", kMQ101);
    logQuest("in Sanctuary", kMQ102);
    // The pre-war part of the intro gives the player a casual walk; the stage that takes
    // it off again was jumped over with the rest. Now, and once more a few seconds later.
    const bool reset = resetAnimArchetype(RE::PlayerCharacter::GetSingleton());
    LOG_I(Core, "intro skip: animation set reset to neutral: {}", reset ? "call sent" : "call REFUSED");
    Puppets::get().resetPlayerAnimSoon();
    // The same for what the pre-war part does to the screen (blur, depth of field, weather).
    screen_fx::clearStuck("the end of the intro skip");
    LOG_I(Core, "intro skip: done");
}

// Runs queued commands from the per-frame hook.
void pump() {
    if (g_step == Step::WaitLoad) {
        // Frames only run again once the loading screen is over and the world is there.
        auto* player = RE::PlayerCharacter::GetSingleton();
        auto* ui = RE::UI::GetSingleton();
        if (!player || !player->parentCell || !player->Get3D() || player->parentCell == g_startCell) return;
        if (ui && ui->GetMenuOpen("LoadingMenu")) return;
        if (g_arrivedAt == std::chrono::steady_clock::time_point{}) {
            g_arrivedAt = std::chrono::steady_clock::now();
            return;
        }
        if (std::chrono::steady_clock::now() - g_arrivedAt < std::chrono::seconds(2)) return;
        g_arrivedAt = {};
        finish();
        return;
    }
    if (g_step != Step::Running) return;
    std::string cmd;
    {
        std::scoped_lock lock(g_queueMtx);
        if (std::chrono::steady_clock::now() < g_nextAt) return;
        if (g_queue.empty()) {
            g_step = Step::WaitLoad;
            return;
        }
        cmd = g_queue.front();
        g_queue.pop_front();
        if (cmd.rfind("wait", 0) == 0) {
            const double secs = std::atof(cmd.c_str() + 4);
            g_nextAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(static_cast<int>(secs * 1000));
            LOG_D(Core, "intro skip: waiting {:.1f} s", secs);
            return;
        }
    }
    const bool travels = cmd.rfind("coc ", 0) == 0 || cmd.rfind("cow ", 0) == 0;
    if (travels) {
        logQuest("after", kMQ101);
        logQuest("after", kMQ102);
    }
    runConsole(cmd);
}

class MenuWatcher final : public RE::BSTEventSink<RE::MenuOpenCloseEvent> {
public:
    RE::BSEventNotifyControl ProcessEvent(const RE::MenuOpenCloseEvent& e,
                                          RE::BSTEventSource<RE::MenuOpenCloseEvent>*) override {
        const std::string_view name = e.menuName.c_str() ? e.menuName.c_str() : "";
        const auto step = g_step.load();
        if (step == Step::Off || step == Step::Done) return RE::BSEventNotifyControl::kContinue;
        LOG_D(Core, "intro skip: menu {} {}", name, e.opening ? "opened" : "closed");
        if (step == Step::WaitLooks && name == "LooksMenu" && !e.opening) {
            if (g_showSpecial) {
                g_step = Step::WaitSpecial;
                main_thread::post([] { showSpecial(); });
            } else {
                main_thread::post([] { startSkip(); });
            }
        } else if (step == Step::WaitSpecial && name == "SPECIALMenu" && !e.opening) {
            main_thread::post([] { startSkip(); });
        }
        return RE::BSEventNotifyControl::kContinue;
    }
};

MenuWatcher g_watcher;

}  // namespace

void configure(const Settings& s) {
    g_enabled = s.skipIntro;
    g_showSpecial = s.introSkipSpecial;
    g_commands.clear();
    std::string cur;
    std::istringstream in(s.introSkipCommands);
    while (std::getline(in, cur, '|')) {
        cur = trim(cur);
        if (!cur.empty()) g_commands.push_back(cur);
    }
    LOG_I(Core, "intro skip {}: {} commands{}", g_enabled ? "on" : "off", g_commands.size(),
          g_showSpecial ? ", S.P.E.C.I.A.L. menu first" : "");
}

void install() {
    static bool done = false;
    if (done) return;
    done = true;
    if (auto* ui = RE::UI::GetSingleton()) ui->RegisterSink<RE::MenuOpenCloseEvent>(&g_watcher);
    main_thread::everyFrame([] { pump(); });
}

void onNewGame() {
    if (!g_enabled) {
        LOG_I(Core, "intro skip: off (skip_intro = 0); normal intro");
        return;
    }
    auto* q = quest(kMQ101);
    if (!q) {
        LOG_W(Core, "intro skip: War Never Changes (MQ101) not found; normal intro");
        return;
    }
    // Only at the very start of a new game, before the mirror.
    if (q->currentStage > 10) {
        LOG_I(Core, "intro skip: MQ101 is already at stage {}; leaving the intro alone", q->currentStage);
        return;
    }
    g_step = Step::WaitLooks;
    LOG_I(Core, "intro skip: armed; create your character at the mirror and the rest is skipped");
}

void runConsole(const std::string& command) {
    auto* factory = RE::ConcreteFormFactory<RE::Script>::GetFormFactory();
    auto* script = factory ? factory->Create() : nullptr;
    if (!script) {
        LOG_E(Core, "console: could not create a script for '{}'", command);
        return;
    }
    LOG_I(Core, "console: {}", command);
    script->SetText(command);
    RE::ScriptCompiler compiler;
    script->CompileAndRun(&compiler, RE::COMPILER_NAME::kSystemWindow, nullptr);
    delete script;
}

}  // namespace wp::plugin::intro_skip
