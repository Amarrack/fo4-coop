#include "screen_fx.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <format>

#include "crash_log.h"
#include "diag.h"
#include "main_thread.h"
#include "rtti_peek.h"

namespace wp::plugin::screen_fx {
namespace {

using clock = std::chrono::steady_clock;

constexpr std::uint32_t kMQ101 = 0x0001ED86;  // War Never Changes: the intro, done at stage 1000

std::atomic<bool> g_fixOnLoad{true};
std::atomic<bool> g_loaded{false};     // a load happened; the report is due
std::atomic<bool> g_newGame{false};
clock::time_point g_reportAt{};
bool              g_reportDue = false;
bool              g_autoTried = false;  // the automatic clean-up runs once per load at most

RE::BSTSmartPointer<RE::BSScript::IVirtualMachine> vm() {
    auto* game = RE::GameVM::GetSingleton();
    return game ? game->GetVM() : nullptr;
}

template <class T>
bool peek(const void* base, std::size_t offset, T& out) {
    return base && rtti::copyBytes(static_cast<const char*>(base) + offset, &out, sizeof(T));
}

// The class name behind an object's first pointer, "" when it can't be read.
std::string classOf(const void* object) {
    std::uintptr_t vtable = 0;
    char name[96]{};
    if (!peek(object, 0, vtable) || !rtti::inGameImage(vtable) || !rtti::className(vtable, name, sizeof(name))) return {};
    return name;
}

std::uint32_t formIdOf(const void* form) {
    std::uint32_t id = 0;
    return peek(form, offsetof(RE::TESForm, formID), id) ? id : 0;
}

// What the image space manager holds this frame. `known` false: the Address Library has
// no entry for it, or the read failed.
struct Screen {
    bool               known = false;
    RE::ImageSpaceData now{};           // the area's values plus every effect on top
    const void*        base = nullptr;  // the area's own image space
    const void*        over = nullptr;  // one that replaces it
    RE::ImageSpaceBaseData::DepthOfField overDof{};
    bool               overRead = false;
};

Screen readScreen() {
    Screen s;
    const auto id = RE::ID::ImageSpaceManager::Singleton;
    static const bool known = crash_log::knowsId(id.id()) && rtti::inGameImage(id.address());
    if (!known) return s;
    const void* manager = nullptr;
    if (!rtti::copyBytes(reinterpret_cast<const void*>(id.address()), &manager, sizeof(manager)) || !manager) return s;
    if (!peek(manager, offsetof(RE::ImageSpaceManager, baseData), s.base) ||
        !peek(manager, offsetof(RE::ImageSpaceManager, overRideBaseData), s.over) ||
        !peek(manager, offsetof(RE::ImageSpaceManager, currentEOFData), s.now))
        return s;
    if (s.over) s.overRead = peek(s.over, offsetof(RE::ImageSpaceBaseData, dofData), s.overDof);
    s.known = true;
    return s;
}

// The weather now and a forced one, as form ids (0 = none or unreadable).
struct Weather {
    bool          known = false;
    std::uint32_t current = 0, forced = 0;
};

Weather readWeather() {
    Weather w;
    const auto id = RE::ID::Sky::Singleton;
    static const bool known = crash_log::knowsId(id.id()) && rtti::inGameImage(id.address());
    if (!known) return w;
    const void* sky = RE::Sky::GetSingleton();
    if (!sky || classOf(sky).find("Sky") == std::string::npos) return w;
    const void* current = nullptr;
    const void* forced = nullptr;
    if (!peek(sky, offsetof(RE::Sky, currentWeather), current) || !peek(sky, offsetof(RE::Sky, overrideWeather), forced)) return w;
    if (current && classOf(current).find("TESWeather") != std::string::npos) w.current = formIdOf(current);
    if (forced && classOf(forced).find("TESWeather") != std::string::npos) w.forced = formIdOf(forced);
    w.known = true;
    return w;
}

std::string dofText(const RE::ImageSpaceBaseData::DepthOfField& d) {
    return std::format("strength {:.2f}, from {:.0f}, over {:.0f}, mode {:.0f}", d.strength, d.distance, d.range, d.mode);
}

int introStage() {
    auto* q = RE::TESForm::GetFormByID<RE::TESQuest>(kMQ101);
    return q ? static_cast<int>(q->currentStage) : -1;
}

void report(const char* when) { LOG_I(Core, "screen {}: {}", when, stateLine()); }

}  // namespace

std::string stateLine() {
    const auto s = readScreen();
    const auto w = readWeather();
    std::string out;
    if (s.known) {
        const auto& m = s.now.modData;
        out += std::format("depth of field of the area [{}]; of effects on top [{}]; blur {:.2f}, double vision {:.2f}, "
                           "radial blur {:.2f}, motion blur {:.2f}, fade {:.2f}; area image space {}; replaced by another: {}",
                           dofText(s.now.baseData.dofData), dofText(m.depthOfField), m.blurRadius, m.doubleVisionStrength,
                           m.radiusBlurStrength, m.motionBlurStrength, m.fadeAmount, s.base ? "set" : "none",
                           !s.over ? "no" : s.overRead ? "YES [" + dofText(s.overDof) + "]" : "YES (unreadable)");
    } else {
        out += "image space values can't be read on this game version";
    }
    if (w.known) out += std::format("; weather {:08X}, forced weather {}", w.current, w.forced ? std::format("{:08X}", w.forced) : "none");
    else out += "; weather can't be read on this game version";
    out += std::format("; intro quest stage {}", introStage());
    return out;
}

std::uint32_t currentWeather() { return readWeather().current; }

SkyFacts skyFacts() {
    SkyFacts f;
    const auto w = readWeather();
    if (!w.known) return f;
    f.known = true;
    f.weather = w.current;
    f.forced = w.forced;
    const void* sky = RE::Sky::GetSingleton();
    const void* region = nullptr;
    if (peek(sky, offsetof(RE::Sky, currentRegion), region) && region && classOf(region).find("TESRegion") != std::string::npos)
        f.region = formIdOf(region);
    return f;
}

bool weatherHarmful(std::uint32_t weather) {
    const auto* w = weather ? RE::TESForm::GetFormByID<RE::TESWeather>(weather) : nullptr;
    return w && (w->weatherSpellData[0].spell || w->weatherSpellData[1].spell);
}

int weatherInClimate(std::uint32_t weather) {
    if (!weather || !readWeather().known) return -1;
    const void* sky = RE::Sky::GetSingleton();
    const void* climate = nullptr;
    if (!peek(sky, offsetof(RE::Sky, currentClimate), climate) || !climate || classOf(climate).find("TESClimate") == std::string::npos)
        return -1;
    // The climate's list of weathers: a chain of (entry, next) pairs, the first inside the record.
    const void* node = static_cast<const char*>(climate) + offsetof(RE::TESClimate, weatherList);
    int entries = 0;
    for (int i = 0; node && i < 256; ++i) {
        const void* entry = nullptr;
        const void* next = nullptr;
        if (!peek(node, 0, entry) || !peek(node, sizeof(void*), next)) return -1;
        const void* form = nullptr;
        if (entry && peek(entry, offsetof(RE::WeatherEntry, weather), form) && form) {
            ++entries;
            if (formIdOf(form) == weather) return 1;
        }
        node = next;
    }
    return entries ? 0 : -1;
}

// Second Steam test: the stuck blur read "strength 0.90, from 190, over 310" among the
// effects on top, with the area itself at "0.50, from 1000 or more". An effect that blurs
// from closer than about seven metres at more than the area's strength is one.
bool blurStuck() {
    const auto s = readScreen();
    if (!s.known) return false;
    const auto& fx = s.now.modData.depthOfField;
    const auto& area = s.now.baseData.dofData;
    return fx.strength > area.strength + 0.15f && fx.distance < 500.f;
}

void clearStuck(const char* why) {
    stopEffects(why);
    endCharacterCreation(why);
}

void stopEffects(const char* why) {
    report(std::format("before the clean-up ({})", why).c_str());

    // 1. Every screen effect record of the game is stopped. Stopping one that isn't running
    //    does nothing; one that a quest wants (a chem, a radiation storm) comes back the
    //    next time the game applies it.
    int stopped = 0, records = 0;
    const auto stopId = RE::ID::ImageSpaceModifierInstanceForm::Stop1;
    const bool canStop = crash_log::knowsId(stopId.id()) && rtti::inGameImage(stopId.address());
    if (auto* data = RE::TESDataHandler::GetSingleton(); data && canStop) {
        auto& all = data->GetFormArray<RE::TESImageSpaceModifier>();
        if (all.size() > 20000) {
            LOG_W(Core, "screen clean-up: the game lists {} screen effect records; that can't be right, none stopped", all.size());
        } else
            for (auto* imod : all) {
            ++records;
            if (!imod || classOf(imod).find("TESImageSpaceModifier") == std::string::npos) continue;
            RE::ImageSpaceModifierInstanceForm::Stop(imod);
            ++stopped;
        }
    }

    // 2. The depth of field the game keeps for aiming down sights.
    std::string aim = "none";
    if (auto* player = RE::PlayerCharacter::GetSingleton()) {
        const auto instanceStop = RE::ID::ImageSpaceModifierInstance::Stop;
        const void* dof = nullptr;
        if (peek(player, offsetof(RE::PlayerCharacter, ironsightsDOFInstance), dof) && dof) {
            if (classOf(dof).find("ImageSpaceModifierInstanceDOF") == std::string::npos) {
                aim = "not what the header says; left alone";
            } else if (!crash_log::knowsId(instanceStop.id()) || !rtti::inGameImage(instanceStop.address())) {
                aim = "found, but the Address Library has no stop function";
            } else {
                player->ironsightsDOFInstance->Stop();
                aim = "stopped";
            }
        }
    }

    // 3. A weather forced by the intro.
    bool scripts = false;
    if (auto v = vm()) {
        v->DispatchStaticCall("Weather", "ReleaseOverride", RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{});
        scripts = true;
    }
    LOG_I(Core, "screen clean-up ({}): {} of {} screen effect records stopped{}; aiming depth of field: {}; forced weather "
                "released by script: {}",
          why, stopped, records, canStop ? "" : " (the Address Library has no stop function)", aim,
          scripts ? "call sent" : "NO script engine");
    // What it looks like afterwards is written two seconds later: effects fade out.
    g_reportAt = clock::now() + std::chrono::seconds(2);
    g_reportDue = true;
}

void endCharacterCreation(const char* why) {
    bool scripts = false;
    if (auto v = vm()) {
        const RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor> none{};
        v->DispatchStaticCall("Game", "SetInChargen", none, false, false, false);
        v->DispatchStaticCall("Game", "SetCharGenHUDMode", none, 0);
        v->DispatchStaticCall("Game", "PrecacheCharGenClear", none);
        scripts = true;
    }
    LOG_I(Core, "screen clean-up ({}): character-creation mode ended by script: {}", why, scripts ? "calls sent" : "NO script engine");
    g_reportAt = clock::now() + std::chrono::seconds(2);
    g_reportDue = true;
}

void requestClear(const char* why) {
    main_thread::post([text = std::string(why)] { clearStuck(text.c_str()); });
}

void onGameLoaded(bool newGame) {
    g_newGame = newGame;
    g_loaded = true;
}

void install(const Settings& s) {
    g_fixOnLoad = s.fixBlur;
    LOG_I(Core, "screen: fix_blur {} (clean-up at the end of the intro skip, and after a load when an effect still "
                "blurs everything from close up on a character whose intro is over)",
          s.fixBlur);
    main_thread::everyFrame([] {
        const auto now = clock::now();
        if (g_loaded.exchange(false)) {
            g_reportAt = now + std::chrono::seconds(6);
            g_reportDue = true;
            g_autoTried = g_newGame.load();  // a new game is cleaned up by the intro skip
        }
        if (!g_reportDue || now < g_reportAt) return;
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player || !player->parentCell || !player->Get3D()) {
            g_reportAt = now + std::chrono::seconds(1);
            return;
        }
        g_reportDue = false;
        report("now");
        // A save from before this fix: the intro is over and a weather is still forced.
        if (!g_autoTried && g_fixOnLoad) {
            g_autoTried = true;
            if (blurStuck() && introStage() >= 1000)
                clearStuck("an effect blurs everything from close up after the intro; this save is from an older intro skip");
        }
    });
}

}  // namespace wp::plugin::screen_fx
