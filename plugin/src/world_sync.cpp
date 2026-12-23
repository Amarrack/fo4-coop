#include "world_sync.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <mutex>
#include <optional>

#include "diag.h"
#include "intro_skip.h"
#include "load_watch.h"
#include "screen_fx.h"
#include "wp/calendar.h"

namespace wp::plugin::world_sync {
namespace {

using clock = std::chrono::steady_clock;

constexpr std::uint32_t kGameYear = 0x00000035;   // the game's own global values
constexpr std::uint32_t kGameMonth = 0x00000036;
constexpr std::uint32_t kGameDay = 0x00000037;
constexpr std::uint32_t kGameHour = 0x00000038;
constexpr std::uint32_t kGameDaysPassed = 0x00000039;
constexpr std::uint32_t kTimeScale = 0x0000003A;

constexpr float kSkipLeastHours = 0.4f;           // less than this in the sleep/wait menu is no sleep
constexpr int   kStaleStormSeconds = 600;         // a harmful weather the host has not seen for this long is let go

std::atomic<bool> g_weather{true}, g_time{true}, g_essential{true}, g_sleep{true};
std::atomic<bool> g_sendNow{false};          // host: the sky or the clock changed, tell the guests now
std::mutex         g_mtx;                    // g_skips
std::vector<float> g_skips;                  // our own sleeps and waits, for the session thread
bool              g_inSession = false;
bool              g_host = false;
// The clock watch (game thread).
bool              g_haveLast = false;        // g_last is what the calendar said a frame ago
GameDate          g_last{};
bool              g_measuring = false;       // the sleep/wait menu is, or just was, open
bool              g_wasLoading = false;
GameDate          g_menuStart{};             // the calendar when it opened
clock::time_point g_menuAt{}, g_lastJump{};
int               g_skipLogs = 0, g_dateSets = 0;
// The sky watch.
clock::time_point g_skyLookAt{}, g_skySeenAt{};
std::uint32_t     g_outdoorRegion = 0;       // host: the weather region of g_outdoorWeather
std::uint32_t     g_weatherTold = 0;         // host: the weather the guests were last sent
bool              g_letGo = false;           // guest: the host's weather is not ours to show right now
int               g_letGoLogs = 0;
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

std::optional<GameDate> readDate() {
    const auto* hour = global(kGameHour);
    const auto* days = global(kGameDaysPassed);
    if (!hour || !days) return std::nullopt;
    GameDate d;
    d.hour = *hour;
    d.daysPassed = *days;
    if (const auto* v = global(kGameDay)) d.day = static_cast<int>(*v);
    if (const auto* v = global(kGameMonth)) d.month = static_cast<int>(*v);
    if (const auto* v = global(kGameYear)) d.year = static_cast<int>(*v);
    return d;
}

void writeDate(const GameDate& d) {
    if (auto* v = global(kGameHour)) *v = d.hour;
    if (auto* v = global(kGameDaysPassed)) *v = d.daysPassed;
    if (auto* v = global(kGameDay)) *v = static_cast<float>(d.day);
    if (auto* v = global(kGameMonth)) *v = static_cast<float>(d.month);
    if (auto* v = global(kGameYear)) *v = static_cast<float>(d.year);
    g_last = d;
    g_haveLast = true;
}

float timeScale() {
    const auto* scale = global(kTimeScale);
    return scale && *scale > 0.f ? *scale : 20.f;
}

std::string hoursText(float hours) {
    const float whole = std::round(hours);
    if (std::fabs(hours - whole) < 0.05f) return std::format("{:.0f} hour{}", whole, whole == 1.f ? "" : "s");
    return std::format("{:.1f} hours", hours);
}

void hud(const std::string& text) { RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true); }

bool sleepMenuOpen() {
    const auto ui = RE::UI::GetSingleton();
    return ui && ui->GetMenuOpen("SleepWaitMenu");
}

// Our own sleep or wait is over: `hours` went by on our calendar alone. The clock is the
// party's, so the calendar goes back to where it would stand without it, and the party is
// asked (see TimeSkip): the hours pass for everyone once every player has slept or waited.
void ownSkip(float hours, const GameDate& now) {
    const float real = std::chrono::duration<float>(clock::now() - g_menuAt).count() * timeScale() / 3600.f;
    hours = (std::min)(std::round(hours * 4.f) / 4.f, kMaxTimeSkipHours);
    if (g_skipLogs++ < 40)
        LOG_I(Sync, "world: we slept or waited {} (our clock went from day {:.3f} to day {:.3f}); the clock is the party's: "
                    "ours is set back and {}",
              hoursText(hours), g_menuStart.daysPassed, now.daysPassed,
              g_host ? "the guests are asked" : "the host is asked");
    writeDate(advance(g_menuStart, real));
    {
        std::scoped_lock lock(g_mtx);
        if (g_skips.size() < 8) g_skips.push_back(hours);
    }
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
    g_sleep = s.partySleep != 0;
    static bool logged = false;
    if (!logged) {
        logged = true;
        LOG_I(Sync, "world: sync_weather {}, sync_time {}, party_sleep {}, player_essential {}", s.syncWeather, s.syncTime,
              s.partySleep, s.playerEssential);
    }
}

bool enabled() { return g_weather.load() || g_time.load(); }

WorldState sample() {
    WorldState s;
    // Inside a building the game's "weather" is that building's own. It is never sent: the
    // guests keep getting the last one we had outside (0, nothing, until we have been out),
    // with how long ago that was.
    if (g_weather) {
        if (outdoors() == 1) {
            if (const auto sky = screen_fx::skyFacts(); sky.weather) {
                g_outdoorWeather = sky.weather;
                g_outdoorRegion = sky.region;
                g_skySeenAt = clock::now();
            }
        }
        s.weather = g_outdoorWeather;
        s.region = g_outdoorRegion;
        if (g_outdoorWeather && g_skySeenAt != clock::time_point{})
            s.skyAgeSec = static_cast<std::uint16_t>(
                std::clamp<long long>(std::chrono::duration_cast<std::chrono::seconds>(clock::now() - g_skySeenAt).count(), 0, 65000));
        g_weatherTold = s.weather;
    }
    // While our own sleep/wait menu is up our calendar is running ahead by itself; what the
    // guests get is where it stood when the menu opened (it is set back to there, see ownSkip).
    if (g_time) {
        if (auto d = readDate()) {
            if (g_measuring) d = g_menuStart;
            s.gameHour = d->hour;
            s.daysPassed = d->daysPassed;
            s.year = static_cast<std::uint16_t>(std::clamp(d->year, 0, 65535));
            s.month = static_cast<std::uint8_t>(std::clamp(d->month, 0, 255));
            s.day = static_cast<std::uint8_t>(std::clamp(d->day, 0, 255));
        }
        if (const auto* scale = global(kTimeScale)) s.timeScale = *scale;
    }
    if (s.weather != g_lastHost.weather || g_logs < 3) {
        ++g_logs;
        LOG_I(Sync, "world (host): weather {:08X} (region {:08X}, seen {} s ago), day {:.3f}, hour {:.2f}, date {}.{}.{}, time scale "
                    "{:.0f}; sent to the guests every five seconds and at once when the weather or the clock jumps",
              s.weather, s.region, s.skyAgeSec, s.daysPassed, s.gameHour, s.day, s.month, s.year, s.timeScale);
    }
    g_lastHost = s;
    return s;
}

void apply(const WorldState& host) {
    const auto now = clock::now();
    // The clock: set when more than two game minutes off. With the host's day count the
    // whole calendar is the host's (day, month, year too); without it only the hour is
    // (around midnight the short way). Not while our own sleep/wait menu is counting hours:
    // that is measured first and then undone (see ownSkip).
    if (g_time && !g_measuring && host.gameHour >= 0.f && host.gameHour <= 24.f) {
        const auto ours = readDate();
        if (ours && host.daysPassed >= 0.f) {
            const float off = std::fabs(ours->daysPassed - host.daysPassed) * 24.f;
            float offHour = std::fabs(ours->hour - host.gameHour);
            if (offHour > 12.f) offHour = 24.f - offHour;
            if (off > 2.f / 60.f || offHour > 2.f / 60.f || (host.year && (ours->day != host.day || ours->month != host.month ||
                                                                         ours->year != host.year))) {
                if (g_dateSets++ < 20 || off > 0.5f)
                    LOG_I(Sync, "world: our calendar said day {:.3f}, hour {:.2f}, date {}.{}.{}; the host's says day {:.3f}, hour "
                                "{:.2f}, date {}.{}.{}; set to the host's",
                          ours->daysPassed, ours->hour, ours->day, ours->month, ours->year, host.daysPassed, host.gameHour, host.day,
                          host.month, host.year);
                GameDate d = *ours;
                d.hour = host.gameHour;
                d.daysPassed = host.daysPassed;
                if (host.year) {
                    d.day = host.day;
                    d.month = host.month;
                    d.year = host.year;
                }
                writeDate(d);
                ++g_timeSets;
            }
        } else if (auto* hour = global(kGameHour)) {
            float off = std::fabs(*hour - host.gameHour);
            if (off > 12.f) off = 24.f - off;
            if (off > 2.f / 60.f) {
                if (g_timeSets++ < 20)
                    LOG_I(Sync, "world: our clock said {:.2f}, the host's says {:.2f}; set to the host's", *hour, host.gameHour);
                *hour = host.gameHour;
                g_haveLast = false;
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
        // Is the host's weather the weather of our own place and moment? Not when it is
        // one that hurts (a radiation storm) and the host has been indoors so long that
        // nobody knows whether it still rages; and not when the host saw it in another
        // weather region and our own climate has no such weather (the Glowing Sea's sky
        // over Sanctuary, the Commonwealth's over Far Harbor). Then our own game's
        // weather shows until the host's is ours again.
        const auto sky = screen_fx::skyFacts();
        const char* notOurs = nullptr;
        if (host.skyAgeSec > kStaleStormSeconds && screen_fx::weatherHarmful(host.weather))
            notOurs = "it does harm (a radiation storm) and the host has not seen the sky for over ten minutes";
        else if (sky.known && host.region != sky.region && screen_fx::weatherInClimate(host.weather) == 0)
            notOurs = "the host saw it in another weather region and our climate here has no such weather";
        if (notOurs) {
            if (!g_letGo) {
                g_letGo = true;
                if (g_forcedWeather) {
                    g_forcedWeather = false;
                    if (auto v = vm())
                        v->DispatchStaticCall("Weather", "ReleaseOverride", RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>{});
                }
                g_lastWeatherSet = 0;
                g_weatherAt = {};
                if (g_letGoLogs++ < 30)
                    LOG_I(Sync, "world: the host's weather {:08X} (region {:08X}, seen {} s ago) is not shown here: {}; our own game's "
                                "weather shows (ours {:08X}, region {:08X})",
                          host.weather, host.region, host.skyAgeSec, notOurs, sky.weather, sky.region);
            }
            g_wasOutdoors = true;
            return;
        }
        if (g_letGo) {
            g_letGo = false;
            if (g_letGoLogs < 40) LOG_I(Sync, "world: the host's weather {:08X} is ours to show again", host.weather);
        }
        const bool cameOut = !g_wasOutdoors;
        g_wasOutdoors = true;
        g_indoorsLogged = false;
        const auto ours = sky.known ? sky.weather : screen_fx::currentWeather();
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
    g_host = host;
    g_haveLast = false;
    g_measuring = false;
    g_skipLogs = g_dateSets = g_letGoLogs = 0;
    g_outdoorRegion = 0;
    g_weatherTold = 0;
    g_letGo = false;
    g_skySeenAt = {};
    g_sendNow = false;
    {
        std::scoped_lock lock(g_mtx);
        g_skips.clear();
    }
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
    g_measuring = false;
    g_haveLast = false;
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

void onFrame() {
    if (!g_inSession) return;
    const auto now = clock::now();
    // A loading screen: the calendar behind it may be another save's. Start afresh.
    if (load_watch::loading()) {
        g_haveLast = false;
        g_measuring = false;
        g_wasLoading = true;
        return;
    }
    // The host comes out of a loading screen (a fast travel passes hours, a loaded save has
    // its own date): the guests get the clock and sky now.
    if (g_wasLoading) {
        g_wasLoading = false;
        if (g_host) g_sendNow = true;
    }
    // The host's sky: a new weather under the open sky goes to the guests at once, so a
    // storm starts for everyone in the same second, not up to five later.
    if (g_host && g_weather && now - g_skyLookAt >= std::chrono::milliseconds(500)) {
        g_skyLookAt = now;
        if (outdoors() == 1) {
            const auto w = screen_fx::currentWeather();
            if (w && w != g_weatherTold) {
                g_weatherTold = w;
                g_sendNow = true;
            }
        }
    }
    if (!g_time) return;
    const auto date = readDate();
    if (!date) return;
    const bool menu = sleepMenuOpen();
    if (!g_measuring) {
        if (menu) {
            // Sleeping in a bed or waiting on a seat: the menu counts the hours on our own
            // calendar. Measured from here until it is closed and the clock is calm again.
            g_measuring = true;
            g_menuStart = g_haveLast ? g_last : *date;
            g_menuAt = g_lastJump = now;
        } else if (g_host && g_haveLast && std::fabs(date->daysPassed - g_last.daysPassed) * 24.f > 0.25f) {
            // The host's clock jumped by itself (a fast travel, a script): the guests' follow now.
            if (g_skipLogs++ < 40)
                LOG_I(Sync, "world (host): our clock jumped from day {:.3f} to day {:.3f}; the guests are told at once",
                      g_last.daysPassed, date->daysPassed);
            g_sendNow = true;
        }
    } else {
        if (g_haveLast && std::fabs(date->daysPassed - g_last.daysPassed) * 24.f > 0.02f) g_lastJump = now;
        if (!menu && now - g_lastJump > std::chrono::seconds(1)) {
            g_measuring = false;
            const float real = std::chrono::duration<float>(now - g_menuAt).count() * timeScale() / 3600.f;
            const float hours = (date->daysPassed - g_menuStart.daysPassed) * 24.f - real;
            if (hours >= kSkipLeastHours) {
                ownSkip(hours, *date);
                if (g_host) g_sendNow = true;
                return;
            }
        } else if (now - g_menuAt > std::chrono::minutes(10)) {
            g_measuring = false;  // the menu never closed: give up on measuring
        }
    }
    g_last = *date;
    g_haveLast = true;
}

bool takeSendNow() { return g_sendNow.exchange(false); }

std::vector<float> takeSkips() {
    std::vector<float> out;
    std::scoped_lock lock(g_mtx);
    out.swap(g_skips);
    return out;
}

void onTimeSkip(const TimeSkip& t, const std::string& who, bool ours) {
    if (!g_inSession || !g_time) return;
    const auto hours = hoursText(t.hours);
    switch (t.phase) {
        case TimeSkipPhase::Asked:
            LOG_I(Sync, "world: {} asked for {} to pass; {} of {} players have slept or waited", ours ? "we" : who, hours,
                  static_cast<int>(t.have), static_cast<int>(t.need));
            if (ours)
                hud(std::format("{} will pass once everyone has slept or waited ({} of {}).", hours, static_cast<int>(t.have),
                                static_cast<int>(t.need)));
            else
                hud(std::format("{} wants {} to pass. Sleep in a bed or wait to agree ({} of {}).", who, hours, static_cast<int>(t.have),
                                static_cast<int>(t.need)));
            break;
        case TimeSkipPhase::Passed:
            // The host's clock is everyone's: it goes forward here, the guests' follow it.
            if (g_host) {
                if (const auto d = readDate()) {
                    const auto later = advance(*d, t.hours);
                    writeDate(later);
                    LOG_I(Sync, "world (host): {} pass for the party: our calendar went from day {:.3f}, hour {:.2f} to day {:.3f}, hour "
                                "{:.2f}, date {}.{}.{}; the guests are told at once",
                          hours, d->daysPassed, d->hour, later.daysPassed, later.hour, later.day, later.month, later.year);
                }
                g_sendNow = true;
            } else {
                LOG_I(Sync, "world: {} pass for the party; our clock follows the host's", hours);
            }
            hud(std::format("{} pass for the party.", hours));
            break;
        case TimeSkipPhase::Lapsed:
            LOG_I(Sync, "world: not every player slept or waited in time; no time passes ({} had asked for {})", ours ? "we" : who, hours);
            hud("Not everyone slept or waited in time: no time passed.");
            break;
    }
}

void afterLoad() {
    // A save made during a session keeps "can't die": taken off again outside one. A save
    // loaded during a session doesn't have it: put on again.
    if (!g_essential) return;
    intro_skip::runConsole(g_inSession ? "setessential 7 1" : "setessential 7 0");
}

}  // namespace wp::plugin::world_sync
