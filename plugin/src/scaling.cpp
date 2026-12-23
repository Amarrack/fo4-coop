#include "scaling.h"
#include "diag.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <mutex>
#include <span>
#include <string>
#include <vector>

#include "puppets.h"
#include "wp/scaling.h"

namespace wp::plugin::scaling {
namespace {

namespace rules = wp::scaling;
using clock = std::chrono::steady_clock;

PartyScaling toMsg(const rules::Rules& r) {
    return {r.healthStep, r.damageStep, r.legendaryStep, r.rangeMeters};
}
rules::Rules fromMsg(const PartyScaling& m) {
    return rules::clamped({m.healthStep, m.damageStep, m.legendaryStep, m.rangeMeters});
}

std::mutex         g_mtx;
rules::Rules       g_own;          // from our INI                       (under g_mtx)
rules::Rules       g_rules;        // of the session we are in           (under g_mtx)
std::vector<Vec3>  g_party;        // our character and the stand-ins    (under g_mtx)
std::atomic<bool>  g_active{false};  // in a session with rules that scale anything
std::atomic<bool>  g_weHost{false};
std::atomic<bool>  g_news{false};    // the rules changed: say so in the log
std::atomic<bool>  g_ended{false};   // the session ended: put the game's settings back

std::atomic<std::uint64_t> g_healthHits{0}, g_damageHits{0};
std::atomic<float>         g_healthGiven{0.f}, g_damageAdded{0.f};

// The game's own legendary chance, one setting per difficulty.
constexpr std::array<const char*, 7> kLegendarySettings{
    "fDiffMultLegendaryChance_VE", "fDiffMultLegendaryChance_E",  "fDiffMultLegendaryChance_N",  "fDiffMultLegendaryChance_H",
    "fDiffMultLegendaryChance_VH", "fDiffMultLegendaryChance_SV", "fDiffMultLegendaryChance_TSV"};
struct Chance {
    RE::Setting* setting = nullptr;
    float        stock = 0.f;
};
std::array<Chance, kLegendarySettings.size()> g_chance{};  // game thread
bool  g_chanceRead = false;
float g_chanceFactor = 1.f;  // what the settings are multiplied by right now

void setLegendary(float factor, const char* why) {
    if (!g_chanceRead) {
        if (factor == 1.f) return;  // never touched: nothing to read or put back
        g_chanceRead = true;
        int found = 0;
        auto* gmst = RE::GameSettingCollection::GetSingleton();
        for (std::size_t i = 0; i < g_chance.size(); ++i) {
            auto* s = gmst ? gmst->GetSetting(kLegendarySettings[i]) : nullptr;
            if (!s || s->GetType() != RE::Setting::SETTING_TYPE::kFloat) continue;
            g_chance[i] = {s, s->GetFloat()};
            ++found;
        }
        LOG_I(Sync, "scaling: the game's legendary chance: {} of {} settings found (normal x{:.2f}, very hard x{:.2f}, "
                    "survival x{:.2f})",
              found, g_chance.size(), g_chance[2].stock, g_chance[4].stock, g_chance[5].stock);
    }
    if (factor == g_chanceFactor) return;
    for (auto& c : g_chance)
        if (c.setting) c.setting->SetFloat(c.stock * factor);
    LOG_I(Sync, "scaling: legendary enemies are x{:.2f} as likely now (was x{:.2f}): {}", factor, g_chanceFactor, why);
    g_chanceFactor = factor;
}

}  // namespace

void configure(const Settings& s) {
    const int m = std::clamp(s.enemyScaling, 0, 2);
    rules::Rules r = rules::rulesFor(static_cast<rules::Mode>(m));
    if (m != 0) {
        if (s.enemyScalingHealth >= 0) r.healthStep = static_cast<std::uint16_t>((std::min)(s.enemyScalingHealth, 60000));
        if (s.enemyScalingDamage >= 0) r.damageStep = static_cast<std::uint16_t>((std::min)(s.enemyScalingDamage, 60000));
        if (s.enemyScalingLegendary >= 0)
            r.legendaryStep = static_cast<std::uint16_t>((std::min)(s.enemyScalingLegendary, 60000));
        if (s.enemyScalingRange > 0) r.rangeMeters = static_cast<std::uint16_t>((std::min)(s.enemyScalingRange, 60000));
        r = rules::clamped(r);
    }
    std::scoped_lock lock(g_mtx);
    static bool logged = false;
    if (!logged || !(r == g_own)) {
        logged = true;
        LOG_I(Sync, "scaling: enemy_scaling {} ({}): if we host, each extra player within {} m of a fight adds {}% enemy "
                    "health, {}% enemy damage and {}% legendary chance",
              m, m == 0 ? "off" : m == 1 ? "normal" : "hard", r.rangeMeters, r.healthStep, r.damageStep, r.legendaryStep);
    }
    g_own = r;
}

PartyScaling hostRules() {
    std::scoped_lock lock(g_mtx);
    return toMsg(g_own);
}

void sessionRules(const PartyScaling& msg, bool weHost) {
    const rules::Rules r = fromMsg(msg);
    std::scoped_lock lock(g_mtx);
    if (r == g_rules && g_weHost.load() == weHost && g_active.load() == r.on()) return;
    g_rules = r;
    g_weHost = weHost;
    g_active = r.on();
    g_ended = false;
    g_news = true;
}

void sessionEnded() {
    std::scoped_lock lock(g_mtx);
    g_rules = {};
    g_active = false;
    g_weHost = false;
    g_party.clear();
    g_ended = true;
}

void onFrame() {
    if (g_ended.exchange(false)) {
        setLegendary(1.f, "the session ended");
        if (const auto h = g_healthHits.exchange(0), d = g_damageHits.exchange(0); h || d)
            LOG_I(Sync, "scaling: this session {} hits on enemies had {:.0f} health given back, {} hits on players had "
                        "{:.0f} damage added",
                  h, g_healthGiven.exchange(0.f), d, g_damageAdded.exchange(0.f));
    }
    const bool news = g_news.exchange(false);
    if (!g_active.load(std::memory_order_relaxed)) {
        if (news) {
            LOG_I(Sync, "scaling: off in this session ({})", g_weHost.load() ? "our enemy_scaling = 0" : "the host's setting");
            setLegendary(1.f, "scaling is off");
        }
        return;
    }
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || !player->parentCell) return;
    const auto at = player->GetPosition();
    const Vec3 own{at.x, at.y, at.z};
    std::vector<Vec3> party;
    party.push_back(own);
    for (const auto& s : Puppets::get().standIns()) {
        if (!s.actor || !s.actor->Get3D()) continue;
        const auto p = s.actor->GetPosition();
        party.push_back({p.x, p.y, p.z});
    }
    rules::Rules r;
    {
        std::scoped_lock lock(g_mtx);
        r = g_rules;
        g_party = party;
    }
    const int count = rules::playersNear(r, own, party);
    static int lastCount = 0;
    if (news || count != lastCount) {
        lastCount = count;
        LOG_I(Sync, "scaling: {} player{} within {} m of us ({}): enemies have x{:.2f} health (a hit of ours keeps {:.0f}% "
                    "of its damage), hit x{:.2f} as hard, legendary x{:.2f} as likely",
              count, count == 1 ? "" : "s", r.rangeMeters, g_weHost.load() ? "our rules, we host" : "the host's rules",
              rules::healthFactor(r, count), rules::keptShare(r, count) * 100.f, rules::damageFactor(r, count),
              rules::legendaryFactor(r, count));
    }
    // Only the host's game rolls enemies (a guest shows the host's).
    static clock::time_point nextChance{};
    if (const auto now = clock::now(); g_weHost.load() && (news || now >= nextChance)) {
        nextChance = now + std::chrono::seconds(2);
        setLegendary(rules::legendaryFactor(r, count), count == 1 ? "we are alone here" : "players are near us");
    } else if (news && !g_weHost.load()) {
        setLegendary(1.f, "the host's game rolls the enemies");
    }
    static clock::time_point nextTotals{};
    if (const auto now = clock::now(); now >= nextTotals) {
        nextTotals = now + std::chrono::seconds(60);
        static std::uint64_t toldH = 0, toldD = 0;
        const auto h = g_healthHits.load(), d = g_damageHits.load();
        if (h != toldH || d != toldD) {
            toldH = h;
            toldD = d;
            LOG_D(Sync, "scaling: so far {} hits on enemies had {:.0f} health given back, {} hits on players had {:.0f} "
                        "damage added",
                  h, g_healthGiven.load(), d, g_damageAdded.load());
        }
    }
}

float keptShareAt(float x, float y, float z) {
    if (!g_active.load(std::memory_order_relaxed)) return 1.f;
    std::scoped_lock lock(g_mtx);
    if (!g_rules.healthStep) return 1.f;
    return rules::keptShare(g_rules, rules::playersNear(g_rules, {x, y, z}, g_party));
}

float damageFactorAt(float x, float y, float z) {
    if (!g_active.load(std::memory_order_relaxed) || !g_weHost.load(std::memory_order_relaxed)) return 1.f;
    std::scoped_lock lock(g_mtx);
    if (!g_rules.damageStep) return 1.f;
    return rules::damageFactor(g_rules, rules::playersNear(g_rules, {x, y, z}, g_party));
}

void noteHealthScaled(float given) {
    g_healthHits.fetch_add(1, std::memory_order_relaxed);
    g_healthGiven.store(g_healthGiven.load(std::memory_order_relaxed) + given, std::memory_order_relaxed);
}

void noteDamageScaled(float added) {
    g_damageHits.fetch_add(1, std::memory_order_relaxed);
    g_damageAdded.store(g_damageAdded.load(std::memory_order_relaxed) + added, std::memory_order_relaxed);
}

}  // namespace wp::plugin::scaling
