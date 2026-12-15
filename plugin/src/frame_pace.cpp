#include "frame_pace.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cwctype>
#include <format>
#include <iterator>
#include <mutex>
#include <string>

#include "diag.h"
#include "main_thread.h"

#include <windows.h>
#include <psapi.h>

namespace wp::plugin::frame_pace {
namespace {

using clock = std::chrono::steady_clock;

std::atomic<bool> g_auto{true};
std::atomic<bool> g_required{true};
std::atomic<bool> g_haveFix{false};  // a high-FPS fix is loaded (set by installedFix)

// Game thread only.
clock::time_point g_last{};
bool              g_looked = false;       // settings and other fixes looked up
RE::Setting*      g_maxTime = nullptr;    // [HAVOK] fMaxTime
RE::Setting*      g_maxTimeComplex = nullptr;
float             g_stockStep = 0, g_stockComplex = 0;
float             g_avgFrame = 0;         // smoothed real frame time, seconds
float             g_realSum = 0, g_gameSum = 0, g_worst = 0;
int               g_frames = 0;
bool              g_engaged = false;

std::mutex g_mtx;
Stats      g_stats;              // under g_mtx
bool       g_fixLooked = false;  // under g_mtx: the loaded modules were searched for a fix

std::string narrow(const wchar_t* w) {
    std::string out;
    for (; w && *w; ++w) out.push_back(*w < 128 ? static_cast<char>(*w) : '?');
    return out;
}

// A loaded module whose file name says it is a high-FPS fix ("HighFPSPhysicsFix.dll").
std::string findOtherFix() {
    HMODULE mods[1024];
    DWORD needed = 0;
    if (!K32EnumProcessModules(GetCurrentProcess(), mods, sizeof(mods), &needed)) return {};
    const auto count = (std::min)(static_cast<std::size_t>(needed / sizeof(HMODULE)), std::size(mods));
    for (std::size_t i = 0; i < count; ++i) {
        wchar_t name[MAX_PATH] = L"";
        if (!K32GetModuleBaseNameW(GetCurrentProcess(), mods[i], name, MAX_PATH)) continue;
        std::wstring lower(name);
        for (auto& c : lower) c = static_cast<wchar_t>(std::towlower(c));
        if (lower.find(L"highfps") != std::wstring::npos || lower.find(L"high_fps") != std::wstring::npos ||
            lower.find(L"high fps") != std::wstring::npos)
            return narrow(name);
    }
    return {};
}

float floatSetting(const char* name, RE::Setting** keep = nullptr) {
    auto* s = RE::GetINISetting(name);
    if (keep) *keep = s;
    if (!s || s->GetType() != RE::Setting::SETTING_TYPE::kFloat) {
        if (keep) *keep = nullptr;
        return 0;
    }
    return s->GetFloat();
}

int intSetting(const char* name) {
    auto* s = RE::GetINISetting(name);
    return s && s->GetType() == RE::Setting::SETTING_TYPE::kInt ? s->GetInt() : -1;
}

void lookUp() {
    g_looked = true;
    g_stockStep = floatSetting("fMaxTime:HAVOK", &g_maxTime);
    g_stockComplex = floatSetting("fMaxTimeComplex:HAVOK", &g_maxTimeComplex);
    const auto other = installedFix();
    LOG_I(Core, "frame pace: the game's physics step is {} (fMaxTime {:.5f}, fMaxTimeComplex {:.5f}); iFPSClamp {}, "
                "iPresentInterval {}; installed high-FPS fix: {}; physics_step = {}",
          g_maxTime ? std::format("{:.1f} ms", g_stockStep * 1000.f) : "NOT FOUND", g_stockStep, g_stockComplex,
          intSetting("iFPSClamp:General"), intSetting("iPresentInterval:Display"), other.empty() ? "none" : other,
          g_auto ? "auto" : "off");
    if (other.empty() && g_required)
        LOG_W(Core, "frame pace: High FPS Physics Fix is NOT installed; co-op will not host or join without it "
                    "(Nexus mod 44798; INI require_high_fps_fix)");
    // A step outside any sane range means the setting isn't what we think: hands off.
    if (g_maxTime && (g_stockStep < 0.002f || g_stockStep > 0.05f)) {
        LOG_W(Core, "frame pace: that physics step is not a value we understand; leaving it alone");
        g_maxTime = nullptr;
    }
    std::scoped_lock lock(g_mtx);
    g_stats.stockStepMs = g_maxTime ? g_stockStep * 1000.f : 0;
    g_stats.physicsStepMs = g_stats.stockStepMs;
}

// Above 60 frames a second the physics step follows the real frame time; at or below,
// the game's own value stands (it already takes more than one step per frame there).
void paceThePhysics(bool otherFix) {
    if (!g_auto || otherFix || !g_maxTime || g_avgFrame <= 0) return;
    const float fps = 1.f / g_avgFrame;
    float want = g_stockStep;
    if (fps > (g_engaged ? 61.f : 63.f)) want = std::clamp(g_avgFrame, 1.f / 300.f, g_stockStep);
    const float now = g_maxTime->GetFloat();
    if (std::abs(want - now) < 0.03f * now) return;
    g_maxTime->SetFloat(want);
    if (g_maxTimeComplex && g_stockComplex > 0) g_maxTimeComplex->SetFloat(want * (g_stockComplex / g_stockStep));
    const bool engaged = want < g_stockStep * 0.97f;
    if (engaged != g_engaged) {
        g_engaged = engaged;
        if (engaged)
            LOG_I(Core, "frame pace: running at {:.0f} frames a second, the physics step now follows the frame time "
                        "({:.1f} ms instead of {:.1f})", fps, want * 1000.f, g_stockStep * 1000.f);
        else LOG_I(Core, "frame pace: back at {:.0f} frames a second, the physics step is the game's own again", fps);
    }
}

}  // namespace

void configure(const Settings& s) {
    g_auto = s.physicsStep != "off";
    g_required = s.requireHighFpsFix;
}

std::string installedFix() {
    std::scoped_lock lock(g_mtx);
    if (!g_fixLooked) {
        g_fixLooked = true;
        g_stats.otherFix = findOtherFix();
        g_haveFix = !g_stats.otherFix.empty();
    }
    return g_stats.otherFix;
}

std::string sessionBlocker() {
    if (!g_required || !installedFix().empty()) return {};
    return "High FPS Physics Fix is not installed. Co-op needs it on every PC so that all games run at the same "
           "speed at any frame rate. Get it from Nexus Mods (Fallout 4, mod 44798) or run the WastelandParty "
           "installer again, then restart the game.";
}

void onFrame() {
    if (!g_looked) lookUp();
    const auto now = clock::now();
    const float game = main_thread::frameDelta();
    const bool otherFix = g_haveFix;  // lookUp asked installedFix
    if (g_last != clock::time_point{}) {
        const float real = std::chrono::duration<float>(now - g_last).count();
        // Not across a pause, a menu or a loading screen (the hook doesn't run there).
        if (real > 0.0005f && real < 0.25f) {
            g_realSum += real;
            g_gameSum += game;
            g_worst = (std::max)(g_worst, real);
            ++g_frames;
            g_avgFrame = g_avgFrame <= 0 ? real : g_avgFrame + (real - g_avgFrame) * 0.05f;
            paceThePhysics(otherFix);
        }
    }
    g_last = now;
    if (g_realSum < 10.f) return;
    {
        std::scoped_lock lock(g_mtx);
        g_stats.fps = static_cast<float>(g_frames) / g_realSum;
        g_stats.worstMs = g_worst * 1000.f;
        g_stats.gameClock = g_gameSum / g_realSum;
        g_stats.physicsStepMs = g_maxTime ? g_maxTime->GetFloat() * 1000.f : 0;
        g_stats.ours = g_engaged;
    }
    g_realSum = g_gameSum = g_worst = 0;
    g_frames = 0;
    LOG_D(Core, "frame pace: {}", describe());
}

Stats stats() {
    std::scoped_lock lock(g_mtx);
    return g_stats;
}

std::string describe() {
    installedFix();
    const auto s = stats();
    if (s.fps <= 0)
        return s.otherFix.empty() ? "not measured yet; no high-FPS fix installed" : "not measured yet; high-FPS fix " + s.otherFix;
    std::string step = s.physicsStepMs > 0 ? std::format("{:.1f} ms", s.physicsStepMs) : "unknown";
    if (s.ours) step += " (set by us to match the frame rate)";
    else if (!s.otherFix.empty()) step += std::format(" (left to {})", s.otherFix);
    std::string text = std::format("{:.0f} frames a second (longest frame {:.0f} ms), game clock at {:.2f}x real time, "
                                   "physics step {}",
                                   s.fps, s.worstMs, s.gameClock, step);
    // Faster than 60 with nothing pacing the physics: say so plainly.
    if (s.fps > 63.f && !s.ours && s.otherFix.empty())
        text += "; ABOVE 60 FPS WITHOUT A PHYSICS FIX: physics runs too fast";
    if (s.gameClock > 0 && (s.gameClock > 1.05f || s.gameClock < 0.95f))
        text += "; the game clock is off real time (slow motion, or game speed tied to the frame rate)";
    return text;
}

}  // namespace wp::plugin::frame_pace
