#include "intro_skip.h"
#include "rewards.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstring>
#include <format>
#include <cstdlib>
#include <deque>
#include <mutex>
#include <sstream>
#include <string_view>

#include "diag.h"
#include "main_thread.h"
#include "puppets.h"
#include "screen_fx.h"
#include "settings.h"

namespace wp::plugin::intro_skip {
namespace {

constexpr std::uint32_t kMQ101 = 0x0001ED86;  // War Never Changes (pre-war and Vault 111)
constexpr std::uint32_t kMQ102 = 0x0001CC2A;  // Out of Time (from waking in the vault)

enum class Step { Off, WaitLooks, WaitSpecial, Running, WaitLoad, WaitMove, WaitBlur, Done };

std::atomic<Step> g_step = Step::Off;
bool g_enabled = true;
bool g_showSpecial = true;
bool g_fixRadio = true;
bool g_fixHud = true;
bool g_skipMovie = true;     // close the "War never changes" film as soon as it starts
bool g_skipTalk = true;      // cut the talk at the mirror: straight to the face editor
bool g_starterKit = true;    // a 10mm pistol and 60 rounds for the new character
std::vector<std::string> g_commands;

// Commands still to run, and when the next may run (after a "wait").
std::mutex g_queueMtx;
std::deque<std::string> g_queue;
std::chrono::steady_clock::time_point g_nextAt{};
std::chrono::steady_clock::time_point g_arrivedAt{};  // when our character was first seen standing in Sanctuary
const RE::TESObjectCELL* g_startCell = nullptr;       // the pre-war bathroom the skip starts in
RE::NiPoint3 g_arrivedPos;                             // where our character stood on arriving
std::chrono::steady_clock::time_point g_radioCheckAt{};  // after a load: when to check the radio (0 = no check due)

// ---- Straight to the face editor (Dec 22, Nick's ask) ----
// What a new game does before the face editor opens (read from the game's own scripts,
// QF_MQ101_0001ED86 stage 0 and SF_MQ101_001_MirrorScene_000A7D3C):
//  1. Game.PlayBink("Intro.bk2", interruptible): the film, shown by the menu "PlayBinkMenu".
//     Any key ends it; we ask the menu to close 0.3 s after it opened.
//  2. The player is put at the bathroom sink and the scene MQ101_001_MirrorScene starts:
//     phase 0 waits for the sink, phase 1 is a 3 s timer under the fade-in, phases 2 to 7
//     are the lines of the player and the spouse (their ends set MQ101 stages 10, 12 and
//     15: house sounds and radio, the spouse's package, the spouse's remarks while you
//     edit), and phase 8 calls Game.ShowRaceMenu(None, 0, female spouse, male spouse, None).
//     We stop the scene when it reaches phase 2 and make that call ourselves. Stages 10 to
//     15 are then never set; nothing after the mirror needs them, since the skip jumps to
//     Sanctuary when the editor closes.
// If the editor has not opened four seconds after our call, the scene is started again
// and the game's own talk plays: slower, but never stuck.
constexpr std::uint32_t kMirrorScene = 0x000A7D3C;
constexpr std::uint32_t kSpouseMaleBase = 0x000A7D34;    // MQ101 alias SpouseMale (unique actor)
constexpr std::uint32_t kSpouseFemaleBase = 0x000A7D35;  // MQ101 alias SpouseFemale
constexpr std::uint32_t kSceneActive = 0x1;              // BGSScene::BOOL_BITS::kActive
constexpr std::uint32_t kPhaseFirstLine = 2, kPhaseEditor = 8;

enum class Talk { Watching, Stopping, Asked, Done };
Talk g_talk = Talk::Done;
std::chrono::steady_clock::time_point g_talkAt{};
std::atomic<std::int64_t> g_movieOpenedMs{0};  // steady clock, ms; 0 = no film on screen
bool g_movieAsked = false;

std::int64_t nowMs() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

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

// The Pip-Boy radio. Out of Time (MQ102) stage 10 is the vault exit elevator and stage 15
// "radios on"; only then does the Pip-Boy list any station. Builds before this one skipped
// both (they only started MQ102, at stage 0, "Exit Vault 111"), so the game still thought
// the player was in the vault and the radio tab stayed empty. A skipped game is one where
// the war is over (MQ101 done), the "Exit Vault 111" objective was never shown, and the
// player stands outside. Setting a stage that is already done does nothing, so this may
// run on every load.
void ensureRadio(const char* why) {
    if (!g_fixRadio) return;
    auto* mq101 = quest(kMQ101);
    auto* mq102 = quest(kMQ102);
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!mq101 || !mq102 || !player || !player->parentCell) return;
    if (mq101->currentStage < 1000) return;  // still before the war
    int exitShown = -1;
    for (auto* o : mq102->objectives)
        if (o && o->index == 1) exitShown = static_cast<int>(o->state);
    if (exitShown != 0) return;  // the vault was left the normal way (or no such objective)
    if (player->parentCell->IsInterior()) {
        LOG_D(Core, "intro skip: radio ({}): skipped game, but we are indoors; checked again next load", why);
        return;
    }
    if (mq102->data.flags & 0x0008) {  // "allow repeated stages": setting them again would rerun them
        LOG_W(Core, "intro skip: radio ({}): MQ102 allows repeated stages (flags {:04X}); left alone", why,
              mq102->data.flags);
        return;
    }
    LOG_I(Core, "intro skip: radio ({}): intro was skipped, MQ102 at stage {}; setting stage{} 15 (radios on)", why,
          mq102->currentStage, mq102->currentStage < 10 ? "s 10 and" : "");
    if (mq102->currentStage < 10) runConsole("setstage MQ102 10");
    runConsole("setstage MQ102 15");
    logQuest("radio", kMQ102);
}

// The HUD. The intro quest (MQ101) hides most of it for character creation with
// Game.SetCharGenHUDMode (1 in the house: crosshair only; 2 from the street to the cryo
// pod: crosshair and compass) and sets it back to 0 at a point the skip jumps over. Dec 20
// test: no health, AP or anything else after a skipped intro. Up to Dec 16 the clean-up
// always sent mode 0; since then it only did when the blur stayed, so the HUD stayed hidden.
// Mode 0 is the normal HUD. Sent at the end of every skip and on every load of a game whose
// intro is over, which also fixes characters made by the builds that left it hidden.
void restoreHud(const char* why) {
    if (!g_fixHud) return;
    auto* mq101 = quest(kMQ101);
    if (!mq101 || mq101->currentStage < 1000) return;  // a real intro still running: its own HUD
    auto v = vm();
    if (v) v->DispatchStaticCall("Game", "SetCharGenHUDMode", RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{}, 0);
    LOG_I(Core, "intro skip: HUD ({}): character-creation HUD mode set back to 0 (full HUD): {}", why,
          v ? "call sent" : "NO script engine");
}

class NoopCall final : public RE::BSScript::IStackCallbackFunctor {
public:
    void operator()(RE::BSScript::Variable) override {}
    void CallQueued() override {}
    void CallCanceled() override {}
    void StartMultiDispatch() override {}
    void EndMultiDispatch() override {}
};

// Papyrus Scene.Stop / Scene.Start on the mirror scene (it carries a script, so the game
// has bound a script object to it; one is bound by us if the call is refused all the same).
bool callMirrorScene(const char* fn) {
    auto v = vm();
    auto* form = RE::TESForm::GetFormByID(kMirrorScene);
    if (!v || !form || form->GetFormType() != RE::ENUM_FORM_ID::kSCEN) return false;
    const auto type = static_cast<std::uint32_t>(RE::BSScript::kScene);
    const auto& handles = v->GetObjectHandlePolicy();
    const auto h = handles.GetHandleForObject(type, form);
    if (h == handles.EmptyHandle()) return false;
    using Callback = RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>;
    if (v->DispatchMethodCall(h, "Scene", fn, Callback{new NoopCall})) return true;
    return ensureScriptObject(form, type) && v->DispatchMethodCall(h, "Scene", fn, Callback{new NoopCall});
}

// The two spouses standing at the mirror (the face editor swaps the player with one of
// them when the sex is changed, so it needs both).
RE::TESObjectREFR* spouse(std::uint32_t baseId) {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* cell = player ? player->parentCell : nullptr;
    if (!cell) return nullptr;
    RE::TESObjectREFR* found = nullptr;
    cell->spinLock.lock();
    if (cell->references.size() < 200000) {
        for (const auto& r : cell->references) {
            auto* ref = r.get();
            auto* base = ref ? ref->GetObjectReference() : nullptr;
            if (base && base->GetFormID() == baseId && !ref->IsDeleted()) {
                found = ref;
                break;
            }
        }
    }
    cell->spinLock.unlock();
    return found;
}

// Per frame while a new game waits for the face editor.
void mirrorTalk() {
    if (g_talk == Talk::Done) return;
    auto* scene = RE::TESForm::GetFormByID<RE::BGSScene>(kMirrorScene);
    auto* ui = RE::UI::GetSingleton();
    if (!scene || !ui) return;
    const auto now = std::chrono::steady_clock::now();
    const bool active = (scene->niFlags.flags & kSceneActive) != 0;
    if (ui->GetMenuOpen("LooksMenu")) {
        if (g_talk != Talk::Watching)
            LOG_I(Core, "intro skip: mirror: the face editor is open {} ms after it was asked for; the talk was skipped",
                  std::chrono::duration_cast<std::chrono::milliseconds>(now - g_talkAt).count());
        g_talk = Talk::Done;
        return;
    }
    if (g_talk == Talk::Watching) {
        if (!active || scene->currentActivePhase < kPhaseFirstLine || scene->currentActivePhase >= kPhaseEditor) return;
        if (!spouse(kSpouseFemaleBase) || !spouse(kSpouseMaleBase)) {
            LOG_W(Core, "intro skip: mirror: the spouses were not found in the bathroom (female {}, male {}); the "
                        "game's own talk plays",
                  spouse(kSpouseFemaleBase) ? "found" : "MISSING", spouse(kSpouseMaleBase) ? "found" : "MISSING");
            g_talk = Talk::Done;
            return;
        }
        const bool ok = callMirrorScene("Stop");
        LOG_I(Core, "intro skip: mirror: the scene reached phase {} (the first line); Scene.Stop {}", scene->currentActivePhase,
              ok ? "sent" : "REFUSED: the game's own talk plays");
        g_talk = ok ? Talk::Stopping : Talk::Done;
        g_talkAt = now;
        return;
    }
    if (g_talk == Talk::Stopping) {
        if (active && now - g_talkAt < std::chrono::milliseconds(1500)) return;
        auto* female = spouse(kSpouseFemaleBase);
        auto* male = spouse(kSpouseMaleBase);
        auto v = vm();
        // Game.ShowRaceMenu(akMenuTarget, uiMode, akMenuSpouseFemale, akMenuSpouseMale, akVendor),
        // with what the scene's phase 8 passes.
        const bool ok = v && female && male &&
                        v->DispatchStaticCall("Game", "ShowRaceMenu",
                                              RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{new NoopCall},
                                              static_cast<RE::TESObjectREFR*>(nullptr), 0, female, male,
                                              static_cast<RE::TESObjectREFR*>(nullptr));
        LOG_I(Core, "intro skip: mirror: the scene is {} {} ms after the stop; face editor asked for (spouses {:08X}, {:08X}): {}",
              active ? "STILL RUNNING" : "over",
              std::chrono::duration_cast<std::chrono::milliseconds>(now - g_talkAt).count(),
              female ? female->GetFormID() : 0u, male ? male->GetFormID() : 0u, ok ? "call sent" : "REFUSED");
        g_talk = Talk::Asked;
        g_talkAt = now;
        return;
    }
    if (g_talk == Talk::Asked && now - g_talkAt > std::chrono::seconds(4)) {
        const bool ok = callMirrorScene("Start");
        LOG_W(Core, "intro skip: mirror: no face editor 4 s after it was asked for; the game's own scene is started "
                    "again (Scene.Start {}). Set intro_skip_mirror_talk = 0 if this repeats",
              ok ? "sent" : "REFUSED");
        g_talk = Talk::Done;
    }
}

// The film: asked to close 0.3 s after its menu opened (it is "interruptible": any key
// does the same).
void movie() {
    const auto opened = g_movieOpenedMs.load();
    if (!opened) return;
    auto* ui = RE::UI::GetSingleton();
    if (!ui || !ui->GetMenuOpen("PlayBinkMenu")) {
        if (g_movieAsked) LOG_I(Core, "intro skip: film: closed {} ms after it opened", nowMs() - opened);
        g_movieOpenedMs = 0;
        g_movieAsked = false;
        return;
    }
    const auto age = nowMs() - opened;
    if (!g_movieAsked && age >= 300) {
        g_movieAsked = true;
        if (auto* queue = RE::UIMessageQueue::GetSingleton())
            queue->AddMessage(RE::BSFixedString("PlayBinkMenu"), RE::UI_MESSAGE_TYPE::kHide);
        LOG_I(Core, "intro skip: film: asked to close (any key does the same)");
    } else if (g_movieAsked && age > 5000) {
        LOG_W(Core, "intro skip: film: still on screen 5 s after it was asked to close; press any key. Set "
                    "intro_skip_movie = 0 if this repeats");
        g_movieOpenedMs = 0;
        g_movieAsked = false;
    }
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
    if (g_starterKit) {
        // Something to start with (Dec 22, Nick's ask): a 10mm pistol (00004822) and 60 rounds
        // of 10mm (0001F276). Every player's own game runs this for its own new character.
        // Added last, just before the jump, so no stage set earlier in the list can take them away.
        auto at = g_queue.begin();
        while (at != g_queue.end() && at->rfind("wait", 0) != 0 && at->rfind("coc ", 0) != 0 && at->rfind("cow ", 0) != 0)
            ++at;
        at = g_queue.insert(at, "player.additem 0001F276 60");
        g_queue.insert(at, "player.additem 00004822 1");
    }
    g_nextAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(1200);  // let the fade finish
}

// The two state words of our character, for the log: the second test's stuck character
// read "FFF00100" in the second word where a free one reads "FF100100" (bits 21 to 23).
std::chrono::steady_clock::time_point g_travelHeldSince{};  // the jump waits for the mirror's animation

std::string stateBits(RE::PlayerCharacter* player) {
    std::uint32_t raw[2] = {0, 0};
    std::memcpy(raw, reinterpret_cast<const std::byte*>(static_cast<const RE::ActorState*>(player)) + 8, sizeof(raw));
    return std::format("{:08X} {:08X}", raw[0], raw[1]);
}

// After the commands, in steps. History:
//  - First it waited for the loading screen to close, but the wait only began on the first
//    frame after that loading screen, so it ran at the next load or never (first Steam
//    test, Dec 16): no clean-up of the screen, and the pre-war walk stayed.
//  - Then everything ran two seconds after arriving (fade in, animation set reset, screen
//    clean-up, end of character-creation mode). On a new character that left it unable to
//    move for good (second Steam test), while the very same clean-up from the F6 button on
//    a loaded save was harmless. Which call did it is not known.
// So now nothing is touched until our character has walked two metres, which proves it is
// free; then the screen effects are stopped, and only if the blur is still there three
// seconds later is character-creation mode ended by script. Each step logs the state bits.
void afterArrival() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    auto* ui = RE::UI::GetSingleton();
    if (!player || !player->parentCell || !player->Get3D()) return;
    const auto now = std::chrono::steady_clock::now();
    const auto here = player->GetPosition();
    if (g_step == Step::WaitLoad) {
        // Frames only run again once the loading screen is over and the world is there.
        if (player->parentCell == g_startCell || (ui && ui->GetMenuOpen("LoadingMenu"))) return;
        if (g_arrivedAt == std::chrono::steady_clock::time_point{}) {
            g_arrivedAt = now;
            return;
        }
        if (now - g_arrivedAt < std::chrono::seconds(2)) return;
        g_arrivedAt = now;
        g_arrivedPos = here;
        logQuest("in Sanctuary", kMQ101);
        logQuest("in Sanctuary", kMQ102);
        LOG_I(Core, "intro skip: arrived; state bits {}. Waiting for our character to walk two metres before anything "
                    "else is touched",
              stateBits(player));
        if (player->inSyncAnim) {
            // Arrived stuck all the same: the mark is taken off, which is all that is known to
            // differ from a free character.
            player->inSyncAnim = 0;
            LOG_W(Core, "intro skip: our character arrived still marked as in a paired animation (the black world "
                        "and no movement of the Dec 21 test); mark taken off, state bits now {}",
                  stateBits(player));
        }
        g_step = Step::WaitMove;
        return;
    }
    if (g_step == Step::WaitMove) {
        const float moved = std::sqrt((here.x - g_arrivedPos.x) * (here.x - g_arrivedPos.x) +
                                      (here.y - g_arrivedPos.y) * (here.y - g_arrivedPos.y));
        const bool walked = moved > 140.f;
        if (!walked && now - g_arrivedAt < std::chrono::seconds(45)) return;
        if (walked) {
            LOG_I(Core, "intro skip: our character walks ({:.1f} m); state bits {}", moved / 70.f, stateBits(player));
            // The mirror changed our character's record (sex, head, face); the body on
            // our own screen is built again from it, or we keep seeing the old head while
            // the other players see the right one (Dec 21 test). Before the animation
            // reset below, which waits for the body to be there.
            Puppets::get().checkOwnHead("end of the intro skip", true);
            // The pre-war part of the intro gives the player a casual walk; the stage that
            // takes it off again was jumped over with the rest. Reset in three seconds.
            Puppets::get().resetPlayerAnimSoon();
        } else {
            LOG_W(Core, "intro skip: our character has NOT moved in 45 s; state bits {}. The animation set is left alone",
                  stateBits(player));
        }
        // What the pre-war part does to the screen (the blur from three metres on).
        screen_fx::stopEffects("the end of the intro skip");
        g_nextAt = now + std::chrono::seconds(3);
        g_step = Step::WaitBlur;
        return;
    }
    if (g_step == Step::WaitBlur) {
        if (now < g_nextAt) return;
        const bool blurred = screen_fx::blurStuck();
        LOG_I(Core, "intro skip: three seconds after the screen effects were stopped the blur is {}; state bits {}",
              blurred ? "STILL THERE: ending character-creation mode by script too" : "gone", stateBits(player));
        if (blurred) screen_fx::endCharacterCreation("the blur outlasted the first clean-up");
        g_step = Step::Done;
        ensureRadio("end of the intro skip");  // in case intro_skip_commands lacks stages 10 and 15
        restoreHud("end of the intro skip");
        LOG_I(Core, "intro skip: done");
    }
}

// Runs queued commands from the per-frame hook.
void pump() {
    {
        bool due = false;
        {
            std::scoped_lock lock(g_queueMtx);
            if (g_radioCheckAt != std::chrono::steady_clock::time_point{} &&
                std::chrono::steady_clock::now() >= g_radioCheckAt) {
                auto* ui = RE::UI::GetSingleton();
                if (!ui || !ui->GetMenuOpen("LoadingMenu")) {
                    g_radioCheckAt = {};
                    due = true;
                }
            }
        }
        if (due) {
            ensureRadio("game loaded");
            restoreHud("game loaded");
        }
    }
    if (g_step == Step::WaitLooks) {
        movie();
        mirrorTalk();
    }
    if (g_step == Step::WaitLoad || g_step == Step::WaitMove || g_step == Step::WaitBlur) {
        afterArrival();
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
        // Dec 21 evening test: one new character in two arrived in a black world and could
        // not move. Its state read "in a paired animation" (second word, bit 21) on arrival,
        // the free one's did not: leaving the mirror is such an animation, and the jump to
        // Sanctuary sometimes cut it short (the same bit was in the second Steam test's stuck
        // character). The jump now waits until that animation is over, six seconds at most.
        auto* player = RE::PlayerCharacter::GetSingleton();
        const auto now = std::chrono::steady_clock::now();
        if (player && player->inSyncAnim) {
            if (g_travelHeldSince == std::chrono::steady_clock::time_point{}) {
                g_travelHeldSince = now;
                LOG_I(Core, "intro skip: our character is still in the mirror's animation (state bits {}); the jump "
                            "waits for it to end",
                      stateBits(player));
            }
            if (now - g_travelHeldSince < std::chrono::seconds(6)) {
                std::scoped_lock lock(g_queueMtx);
                g_queue.push_front(cmd);
                return;
            }
            LOG_W(Core, "intro skip: still in the mirror's animation after 6 s (state bits {}); jumping anyway",
                  stateBits(player));
        } else if (player) {
            LOG_I(Core, "intro skip: our character is free to go (state bits {}{})", stateBits(player),
                  g_travelHeldSince == std::chrono::steady_clock::time_point{}
                      ? "" : std::format(", waited {} ms", std::chrono::duration_cast<std::chrono::milliseconds>(
                                                               now - g_travelHeldSince).count()));
        }
        g_travelHeldSince = {};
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
        if (step == Step::WaitLooks && g_skipMovie && name == "PlayBinkMenu" && e.opening) g_movieOpenedMs = nowMs();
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
    g_fixRadio = s.introSkipRadio;
    g_fixHud = s.introSkipHud;
    g_skipMovie = s.introSkipMovie;
    g_skipTalk = s.introSkipMirrorTalk;
    g_starterKit = s.introSkipStarterKit;
    g_commands.clear();
    std::string cur;
    std::istringstream in(s.introSkipCommands);
    while (std::getline(in, cur, '|')) {
        cur = trim(cur);
        if (!cur.empty()) g_commands.push_back(cur);
    }
    LOG_I(Core, "intro skip {}: {} commands{}; film {}, talk at the mirror {}, 10mm pistol and 60 rounds {}",
          g_enabled ? "on" : "off", g_commands.size(), g_showSpecial ? ", S.P.E.C.I.A.L. menu first" : "",
          g_skipMovie ? "skipped" : "shown", g_skipTalk ? "skipped" : "played", g_starterKit ? "given" : "not given");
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
    g_talk = g_skipTalk ? Talk::Watching : Talk::Done;
    g_movieOpenedMs = 0;
    g_movieAsked = false;
    g_step = Step::WaitLooks;
    LOG_I(Core, "intro skip: armed; create your character at the mirror and the rest is skipped");
}

bool busy() {
    const auto step = g_step.load();
    return step != Step::Off && step != Step::Done;
}

void afterLoad() {
    // Checked from the per-frame pump a few seconds in, once the world is there.
    std::scoped_lock lock(g_queueMtx);
    g_radioCheckAt = std::chrono::steady_clock::now() + std::chrono::seconds(5);
}

void runConsole(const std::string& command) {
    auto* factory = RE::ConcreteFormFactory<RE::Script>::GetFormFactory();
    auto* script = factory ? factory->Create() : nullptr;
    if (!script) {
        LOG_E(Core, "console: could not create a script for '{}'", command);
        return;
    }
    LOG_I(Core, "console: {}", command);
    // What this mod adds to our own player is no reward of the game's (rewards.h).
    if (constexpr std::string_view add = "player.additem "; command.rfind(add, 0) == 0) {
        const char* at = command.c_str() + add.size();
        if (*at == '"') ++at;
        char* end = nullptr;
        const auto item = std::strtoul(at, &end, 16);
        if (end && *end == '"') ++end;
        const auto count = end && end != at ? std::strtoul(end, nullptr, 10) : 0ul;
        if (item && count) rewards::ours(static_cast<std::uint32_t>(item), static_cast<std::uint32_t>(count));
    }
    script->SetText(command);
    RE::ScriptCompiler compiler;
    script->CompileAndRun(&compiler, RE::COMPILER_NAME::kSystemWindow, nullptr);
    delete script;
}

}  // namespace wp::plugin::intro_skip
