#include "anim_events.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstring>
#include <mutex>
#include <unordered_set>

#include "diag.h"
#include "combat_fx.h"
#include "rtti_peek.h"

#include <windows.h>

namespace wp::plugin::anim_events {
namespace {

using Holder = RE::IAnimationGraphManagerHolder;
using notify_t = bool (*)(Holder*, const RE::BSFixedString&);

constexpr std::size_t kNotify = 0x01;      // NotifyAnimationGraphImpl
constexpr std::size_t kMaxQueued = 64;     // per tick; more than that is a runaway
constexpr std::size_t kMaxPerSecond = 40;

std::atomic<notify_t>      g_orig{nullptr};
std::atomic<const Holder*> g_player{nullptr};
std::atomic<bool>          g_enabled{true};
bool                       g_tried = false;  // game thread
std::atomic<int>           g_sneakRefused{0};  // our graph said no to 'sneakStart'

std::mutex                      g_mtx;
std::vector<std::string>        g_queue;
std::unordered_set<std::string> g_skip;   // lower case
std::unordered_set<std::string> g_seen;   // names logged once
std::chrono::steady_clock::time_point g_windowStart{};
std::size_t                     g_inWindow = 0;
bool                            g_floodLogged = false;

std::atomic<bool> g_jetpack{false};  // our own character's jetpack is firing

std::string lower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool thunk(Holder* self, const RE::BSFixedString& event) {
    const auto orig = g_orig.load();
    const bool taken = orig ? orig(self, event) : false;
    if (self != g_player.load(std::memory_order_relaxed) || !g_enabled.load(std::memory_order_relaxed)) return taken;
    const char* text = event.c_str();
    if (!text || !*text) return taken;
    std::string name(text);
    if (name.size() > 64) return taken;
    const auto key = lower(name);
    if (!taken && key == "sneakstart") g_sneakRefused.fetch_add(1, std::memory_order_relaxed);
    if (key == "jetpackstart" && taken) g_jetpack.store(true, std::memory_order_relaxed);
    else if (key == "startupwarddrift") g_jetpack.store(false, std::memory_order_relaxed);
    bool first = false;
    bool queued = false;
    {
        std::scoped_lock lock(g_mtx);
        first = g_seen.size() < 400 && g_seen.insert(key + (taken ? "+" : "-")).second;
        // The ends of held actions are sent even when our own graph has no use for them
        // (retest 11: 'attackRelease' was never taken here, so the stand-in elsewhere
        // kept its trigger pulled and the single shot sounded like automatic fire).
        const bool ending = key == "attackrelease" || key == "blockstop" || key == "sprintstop" || key == "sneakstop" ||
                            key.ends_with("sightedend");
        // A stagger travels with its direction and strength (combat_fx.h), not as a bare event.
        const bool stagger = taken && key == "staggerstart" && combat_fx::takesStagger();
        if (stagger) combat_fx::ownStaggerEvent();
        if ((taken || ending) && !stagger && !g_skip.contains(key)) {
            const auto now = std::chrono::steady_clock::now();
            if (now - g_windowStart > std::chrono::seconds(1)) {
                g_windowStart = now;
                g_inWindow = 0;
            }
            if (++g_inWindow <= kMaxPerSecond && g_queue.size() < kMaxQueued) {
                g_queue.push_back(name);
                queued = true;
            } else if (!g_floodLogged) {
                g_floodLogged = true;
                LOG_W(Anim, "more than {} animation events a second from our player; the extra ones aren't sent "
                            "(latest: '{}'). Add noisy names to anim_event_skip.", kMaxPerSecond, name);
            }
        }
    }
    // Every distinct event once, so the log shows what the game uses for each action.
    if (first)
        LOG_I(Anim, "our animation event '{}': {} by our graph{}", name, taken ? "taken" : "NOT taken",
              queued ? ", sent to the others" : (taken ? ", not sent (skip list or flood)" : ""));
    return taken;
}

}  // namespace

bool jetpackFiring() { return g_jetpack.load(std::memory_order_relaxed); }
void jetpackOver() { g_jetpack.store(false, std::memory_order_relaxed); }

void configure(bool enabled, const std::vector<std::string>& skip) {
    g_enabled = enabled;
    std::scoped_lock lock(g_mtx);
    g_skip.clear();
    for (const auto& s : skip) g_skip.insert(lower(s));
}

void ensureHooked(RE::PlayerCharacter* player) {
    if (g_tried || !player) return;
    g_tried = true;
    const Holder* holder = static_cast<const Holder*>(player);
    auto** vtbl = *reinterpret_cast<std::uintptr_t** const*>(holder);
    const auto address = reinterpret_cast<std::uintptr_t>(vtbl);
    const auto base = rtti::imageBase();
    // Ask the game what this table is before patching it: it must be the animation-graph
    // part (at +0x48) of PlayerCharacter, and its notify function must be the game's own.
    char cls[96];
    std::uint32_t offset = 0;
    const bool named = rtti::className(address, cls, sizeof(cls), &offset);
    const bool ours = named && std::strcmp(cls, ".?AVPlayerCharacter@@") == 0 && offset == 0x48;
    LOG_I(Anim, "graph-holder vtable of our player: Fallout4.exe+{:X}, class '{}', part at +{:X} ({})", address - base,
          named ? cls : "unreadable", offset, ours ? "as expected" : "NOT what we expected");
    if (!ours || !rtti::inGameImage(reinterpret_cast<std::uintptr_t>(vtbl[kNotify]))) {
        LOG_E(Anim, "not hooking our player's animation events: unexpected vtable; one-off animations won't be sent");
        return;
    }
    g_orig = reinterpret_cast<notify_t>(vtbl[kNotify]);
    const auto mine = reinterpret_cast<std::uintptr_t>(&thunk);
    if (!REL::WriteSafe(reinterpret_cast<std::uintptr_t>(&vtbl[kNotify]), &mine, sizeof(mine))) {
        LOG_E(Anim, "could not write the animation event hook");
        return;
    }
    g_player = holder;
    LOG_I(Anim, "animation events of our player hooked (notify was +{:X})",
          reinterpret_cast<std::uintptr_t>(g_orig.load()) - base);
}

void watchSneak(RE::PlayerCharacter* player, bool down, bool enabled) {
    using clock = std::chrono::steady_clock;
    static bool              wasSneaking = false;
    static bool              wasDown = false;
    static bool              crouchedDown = false;  // went down in a crouch
    static clock::time_point sneakLostAt{};
    static int               tries = 0;
    static clock::time_point nextAt{};
    static const char*       why = "";

    const int refused = g_sneakRefused.exchange(0, std::memory_order_relaxed);
    if (!player || !enabled) {
        tries = 0;
        return;
    }
    const auto now = clock::now();
    const bool sneaking = player->IsSneaking();
    if (wasSneaking && !sneaking) sneakLostAt = now;
    // The game takes the crouch off a moment before it reports the character down.
    if (down && !wasDown)
        crouchedDown = sneaking || (sneakLostAt != clock::time_point{} && now - sneakLostAt < std::chrono::milliseconds(1500));
    if (!down && wasDown && crouchedDown) {
        crouchedDown = false;
        tries = 8;
        nextAt = now + std::chrono::milliseconds(300);
        why = "we went down in a crouch";
    }
    if (refused > 0 && !down && !sneaking && tries == 0) {
        tries = 1;
        nextAt = now;
        why = "the game has us standing and our animation refused a crouch";
    }
    wasSneaking = sneaking;
    wasDown = down;
    if (down) tries = 0;
    if (tries == 0 || now < nextAt) return;
    if (sneaking) {  // crouched for real since: the key works
        tries = 0;
        return;
    }
    const bool ok = player->NotifyAnimationGraphImpl(RE::BSFixedString("sneakStop"));
    if (ok) {
        LOG_I(Anim, "stuck crouch: our animation was still crouched while the game has us standing ({}); 'sneakStop' "
                    "given to our own animation: taken",
              why);
        tries = 0;
    } else {
        --tries;
        LOG_D(Anim, "stuck crouch check ({}): 'sneakStop' not taken by our animation ({})", why,
              tries > 0 ? "trying again" : "it isn't crouched, or can't stand up now");
        nextAt = now + std::chrono::milliseconds(500);
    }
}

std::vector<std::string> take() {
    std::scoped_lock lock(g_mtx);
    std::vector<std::string> out;
    out.swap(g_queue);
    return out;
}

}  // namespace wp::plugin::anim_events
