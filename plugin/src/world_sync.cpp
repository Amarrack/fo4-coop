#include "world_sync.h"

#include <atomic>
#include <chrono>
#include <cmath>
#include <format>

#include "diag.h"
#include "intro_skip.h"
#include "screen_fx.h"

namespace wp::plugin::world_sync {
namespace {

using clock = std::chrono::steady_clock;

constexpr std::uint32_t kGameHour = 0x00000038;   // the game's own global values
constexpr std::uint32_t kTimeScale = 0x0000003A;

std::atomic<bool> g_weather{true}, g_time{true}, g_essential{true};
bool              g_inSession = false;
bool              g_forcedWeather = false;   // we switched this game's weather to the host's
bool              g_madeEssential = false;
std::uint32_t     g_lastWeatherSet = 0;
clock::time_point g_weatherAt{};
int               g_weatherSets = 0, g_timeSets = 0, g_logs = 0;
std::uint32_t     g_outdoorWeather = 0;      // host: the last weather seen under the open sky
bool              g_wasOutdoors = false;     // guest: under the open sky at the last look
bool              g_indoorsLogged = false;
WorldState        g_lastHost{};

float* global(std::uint32_t id) {
    auto* g = RE::TESForm::GetFormByID<RE::TESGlobal>(id);
    return g ? &g->value : nullptr;
}

RE::BSTSmartPointer<RE::BSScript::IVirtualMachine> vm() {
    auto* game = RE::GameVM::GetSingleton();
    return game ? game->GetVM() : nullptr;
}

// 1 under the open sky, 0 inside a building (an interior cell), -1 unknown (a loading
// screen, no character yet). An interior has a "weather" of its own that has no clouds or
// sky textures: shown outside it is a pink sky (test of 84a0802, the Museum of Freedom).
int outdoors() {
    const auto* player = RE::PlayerCharacter::GetSingleton();
    const auto* cell = player ? player->parentCell : nullptr;
    if (!cell) return -1;
    return cell->IsInterior() ? 0 : 1;
}

}  // namespace

void configure(const Settings& s) {
    g_weather = s.syncWeather;
    g_time = s.syncTime;
    g_essential = s.playerEssential;
    static bool logged = false;
    if (!logged) {
        logged = true;
        LOG_I(Sync, "world: sync_weather {}, sync_time {}, player_essential {}", s.syncWeather, s.syncTime, s.playerEssential);
    }
}

bool enabled() { return g_weather.load() || g_time.load(); }

WorldState sample() {
    WorldState s;
    // Inside a building the game's "weather" is that building's own. It is never sent: the
    // guests keep getting the last one we had outside (0, nothing, until we have been out).
    if (g_weather) {
        if (outdoors() == 1) {
            if (const auto now = screen_fx::currentWeather()) g_outdoorWeather = now;
        }
        s.weather = g_outdoorWeather;
    }
    if (g_time) {
        if (const auto* hour = global(kGameHour)) s.gameHour = *hour;
        if (const auto* scale = global(kTimeScale)) s.timeScale = *scale;
    }
    if (s.weather != g_lastHost.weather || g_logs < 3) {
        ++g_logs;
        LOG_I(Sync, "world (host): weather {:08X}, hour {:.2f}, time scale {:.0f}; sent to the guests every five seconds",
              s.weather, s.gameHour, s.timeScale);
    }
    g_lastHost = s;
    return s;
}

void apply(const WorldState& host) {
    const auto now = clock::now();
    // The clock: set when more than two game minutes off (around midnight the short way).
    if (g_time && host.gameHour >= 0.f && host.gameHour <= 24.f) {
        if (auto* hour = global(kGameHour)) {
            float off = std::fabs(*hour - host.gameHour);
            if (off > 12.f) off = 24.f - off;
            if (off > 2.f / 60.f) {
                if (g_timeSets++ < 20)
                    LOG_I(Sync, "world: our clock said {:.2f}, the host's says {:.2f}; set to the host's", *hour, host.gameHour);
                *hour = host.gameHour;
            }
        }
        if (auto* scale = global(kTimeScale); scale && host.timeScale > 0.f && std::fabs(*scale - host.timeScale) > 0.01f) {
            LOG_I(Sync, "world: our time scale was {:.0f}, the host's is {:.0f}; set to the host's", *scale, host.timeScale);
            *scale = host.timeScale;
        }
    }
    // The sky. Only under the open sky: a switch asked for inside a building does not take,
    // and it left the building's own "weather" stuck on the sky outside (pink). The first
    // switch, and the first after coming out of a building or a loading screen, is at once
    // (fw). A later change of the host's weather is asked for with the game's normal
    // transition (sw); when that has not taken after eight seconds it is done at once.
    // (sw was ignored 24 times in a row in the test of 84a0802; fw has worked every time.)
    if (g_weather && host.weather) {
        const int out = outdoors();
        if (out != 1) {
            if (out == 0 && !g_indoorsLogged) {
                g_indoorsLogged = true;
                LOG_I(Sync, "world: we are inside a building; the sky is left alone until we are out again (the host's weather is {:08X})",
                      host.weather);
            }
            g_wasOutdoors = false;
            return;
        }
        const bool cameOut = !g_wasOutdoors;
        g_wasOutdoors = true;
        g_indoorsLogged = false;
        const auto ours = screen_fx::currentWeather();
        if (ours == host.weather) {
            if (g_lastWeatherSet == host.weather && g_weatherAt != clock::time_point{}) {
                LOG_I(Sync, "world: our weather is the host's now ({:08X})", ours);
                g_weatherAt = {};
            }
        } else if (ours && (cameOut || g_lastWeatherSet != host.weather || g_weatherAt == clock::time_point{} ||
                            now - g_weatherAt > std::chrono::seconds(8))) {
            const bool retry = !cameOut && g_lastWeatherSet == host.weather && g_weatherAt != clock::time_point{};
            const bool atOnce = !g_forcedWeather || cameOut || retry;
            intro_skip::runConsole(std::format("{} {:08X}", atOnce ? "fw" : "sw", host.weather));
            g_forcedWeather = true;
            g_lastWeatherSet = host.weather;
            g_weatherAt = now;
            ++g_weatherSets;
            if (g_weatherSets <= 40 || g_weatherSets % 30 == 0)
                LOG_I(Sync, "world: our weather is {:08X}, the host's {:08X}; switched {} (change {} this session{}{})", ours,
                      host.weather, atOnce ? "at once" : "with the normal transition", g_weatherSets,
                      cameOut ? "; we just came out under the open sky" : "",
                      retry ? "; the last switch had not taken after eight seconds" : "");
        }
    }
}

void sessionStarted(bool host) {
    if (g_inSession) return;
    g_inSession = true;
    g_forcedWeather = false;
    g_lastWeatherSet = 0;
    g_weatherSets = g_timeSets = 0;
    g_logs = 0;
    g_outdoorWeather = 0;
    g_wasOutdoors = false;
    g_indoorsLogged = false;
    g_weatherAt = {};
    if (g_essential) {
        intro_skip::runConsole("setessential 7 1");
        g_madeEssential = true;
        LOG_I(Sync, "world: our character can't die while in this session (player_essential = 1): at no health it goes "
                    "down (see the \"life:\" lines for what happens then)");
    }
    LOG_I(Sync, "world: session started for us as {}", host ? "the host: our sky and clock are everyone's" : "a guest: we follow the host's sky and clock");
}

void sessionEnded() {
    if (!g_inSession) return;
    g_inSession = false;
    if (g_madeEssential) {
        intro_skip::runConsole("setessential 7 0");
        g_madeEssential = false;
    }
    if (g_forcedWeather) {
        g_forcedWeather = false;
        if (auto v = vm())
            v->DispatchStaticCall("Weather", "ReleaseOverride", RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{});
        LOG_I(Sync, "world: session over; the weather is our own game's again ({} changes made, clock set {} times)",
              g_weatherSets, g_timeSets);
    }
}

void afterLoad() {
    // A save made during a session keeps "can't die": taken off again outside one. A save
    // loaded during a session doesn't have it: put on again.
    if (!g_essential) return;
    intro_skip::runConsole(g_inSession ? "setessential 7 1" : "setessential 7 0");
}

}  // namespace wp::plugin::world_sync
