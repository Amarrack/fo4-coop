#include "difficulty.h"
#include "diag.h"

#include <atomic>
#include <chrono>
#include <cstring>
#include <format>
#include <string>

#include "coop_service.h"
#include "crash_log.h"
#include "rtti_peek.h"

namespace wp::plugin::difficulty {
namespace {

using clock = std::chrono::steady_clock;

constexpr std::uint8_t kUnknown = 255;
constexpr std::uint8_t kSurvival = 6;

// PlayerCharacter::SetDifficultyLevel(this, difficulty, force, fromMenu): what the Settings
// menu calls after "Yes" (1.11.240: SettingsMenu's Survival confirm calls it with 6, false,
// true). Not in CommonLibF4.
constexpr std::uint64_t kSetDifficultyId = 2233057;
using SetDifficulty = void (*)(RE::PlayerCharacter*, std::int32_t, bool, bool);

std::atomic<bool> g_force{true};
std::atomic<bool> g_restore{true};

// Game thread only.
bool         g_switched = false;               // we switched our game for this session
std::uint8_t g_before = kUnknown;              // ... from this
bool         g_gaveUp = false;                 // the switch did not take; not tried again
bool         g_fastTravelOff = false;          // fast travel switched off by script (fallback)
bool         g_told = false;                   // the player was told once this session
int          g_putBack = 0;                    // times the player changed it during the session
clock::time_point g_nextTry{};

// The address an instruction `op modrm [rip+rel32]` at `at` (opcode bytes `a`, `b`, total
// length `len`) refers to, or 0 when the bytes there are something else.
std::uintptr_t ripTarget(std::uintptr_t at, std::uint8_t a, std::uint8_t b, std::size_t len) {
    const auto* p = reinterpret_cast<const std::uint8_t*>(at);
    if (p[0] != a || p[1] != b) return 0;
    std::int32_t rel = 0;
    std::memcpy(&rel, p + 2, sizeof(rel));
    return at + len + static_cast<std::intptr_t>(rel);
}

// The setter, once checked to be the function that writes the very difficulty the game's
// GetDifficultyLevel reads. Null on any other build of the game.
SetDifficulty setter() {
    static const SetDifficulty fn = []() -> SetDifficulty {
        const auto get = RE::ID::PlayerCharacter::GetDifficultyLevel;
        const REL::ID set{kSetDifficultyId};
        if (!crash_log::knowsId(get.id()) || !crash_log::knowsId(set.id()) || !rtti::inGameImage(get.address()) ||
            !rtti::inGameImage(set.address())) {
            LOG_W(Core, "difficulty: the Address Library has no difficulty setter (ids {} / {}); the host's "
                        "difficulty can't be applied here, fast travel is switched off instead on Survival",
                  get.id(), set.id());
            return nullptr;
        }
        // GetDifficultyLevel: mov eax, [rip+x]. The setter reads it (mov edi, [rip+x] at +0x40)
        // and writes it (mov [rip+x], edx at +0x8A).
        const auto read = ripTarget(get.address(), 0x8B, 0x05, 6);
        const auto setRead = ripTarget(set.address() + 0x40, 0x8B, 0x3D, 6);
        const auto setWrite = ripTarget(set.address() + 0x8A, 0x89, 0x15, 6);
        if (!read || read != setRead || read != setWrite) {
            LOG_W(Core, "difficulty: the game's difficulty setter isn't where this build expects it "
                        "(read {:X}, setter reads {:X}, writes {:X}); left alone, fast travel is switched off "
                        "instead on Survival",
                  read, setRead, setWrite);
            return nullptr;
        }
        LOG_I(Core, "difficulty: found the game's own difficulty switch (id {}, the one the Settings menu uses)",
              set.id());
        return reinterpret_cast<SetDifficulty>(set.address());
    }();
    return fn;
}

RE::BSTSmartPointer<RE::BSScript::IVirtualMachine> vm() {
    auto* game = RE::GameVM::GetSingleton();
    return game ? game->GetVM() : nullptr;
}

void fastTravel(bool on) {
    if (auto v = vm()) {
        v->DispatchStaticCall("Game", "EnableFastTravel", RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{},
                              on);
        LOG_I(Core, "difficulty: fast travel switched {} by script", on ? "back on" : "OFF (the host plays on Survival)");
    } else {
        LOG_W(Core, "difficulty: no script machine; fast travel left as it is");
    }
}

void hud(const std::string& msg) { RE::SendHUDMessage::ShowHUDMessage(msg.c_str(), nullptr, false, true); }

bool set(std::uint8_t d) {
    auto fn = setter();
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!fn || !player) return false;
    fn(player, d, false, true);
    return true;
}

// Fallback: the game can't be switched, but Survival's "no fast travel" is still kept.
void fallback(std::uint8_t host) {
    if (host == kSurvival && !g_fastTravelOff) {
        g_fastTravelOff = true;
        fastTravel(false);
        if (!g_told) {
            g_told = true;
            hud("Co-op: the host plays on Survival. Fast travel is off for this session.");
        }
    }
}

}  // namespace

void configure(const Settings& s) {
    g_force = s.forceDifficulty;
    g_restore = s.restoreDifficulty;
}

std::uint8_t current() {
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player) return kUnknown;
    return static_cast<std::uint8_t>(player->GetDifficultyLevel());
}

bool switched() { return g_switched; }
std::uint8_t ownBefore() { return g_before; }

void keepHosts(std::uint8_t host) {
    if (host == kUnknown || host > kSurvival) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;  // main menu or loading
    const auto now = current();
    if (now == host) return;
    if (!g_force || g_gaveUp || !setter()) {
        if (g_force && !g_gaveUp && !setter()) g_gaveUp = true;
        fallback(host);
        return;
    }
    const auto t = clock::now();
    if (t < g_nextTry) return;
    g_nextTry = t + std::chrono::seconds(3);

    const bool first = !g_switched;
    if (first) {
        g_switched = true;
        g_before = now;
    } else {
        ++g_putBack;
    }
    set(host);
    const auto after = current();
    if (after != host) {
        g_gaveUp = true;
        LOG_W(Core, "difficulty: switching our game from {} to the host's {} did not take (it says {}); not tried "
                    "again this session",
              difficultyName(now), difficultyName(host), difficultyName(after));
        fallback(host);
        return;
    }
    if (first) {
        LOG_I(Core, "difficulty: our game switched from {} to the host's {} for this session{}", difficultyName(now),
              difficultyName(host), host == kSurvival ? " (Survival's rules: no fast travel, saving in beds, needs)" : "");
        if (!g_told) {
            g_told = true;
            hud(std::format("Co-op: the host plays on {}. Your game does too for this session.", difficultyName(host)));
        }
    } else {
        LOG_I(Core, "difficulty: our game was set to {} during the session; put back to the host's {} (time {})",
              difficultyName(now), difficultyName(host), g_putBack);
        hud(std::format("Co-op: the host's difficulty ({}) applies while you play together.", difficultyName(host)));
    }
}

void sessionEnded() {
    if (g_switched && g_restore && g_before != kUnknown && setter()) {
        const auto now = current();
        if (now != g_before) {
            set(g_before);
            LOG_I(Core, "difficulty: session over; our game is back on its own {} (was the host's {}), now {}",
                  difficultyName(g_before), difficultyName(now), difficultyName(current()));
            hud(std::format("Co-op: your game is back on {}.", difficultyName(g_before)));
        }
    } else if (g_switched) {
        LOG_I(Core, "difficulty: session over; our game stays on {} (restore_difficulty = 0)", difficultyName(current()));
    }
    if (g_fastTravelOff) fastTravel(true);
    g_switched = false;
    g_before = kUnknown;
    g_gaveUp = false;
    g_fastTravelOff = false;
    g_told = false;
    g_putBack = 0;
    g_nextTry = {};
}

}  // namespace wp::plugin::difficulty
