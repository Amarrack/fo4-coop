#include "suit.h"
#include "diag.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <format>
#include <map>
#include <mutex>
#include <string>
#include <vector>

#include "anim_events.h"
#include "crash_log.h"
#include "load_watch.h"
#include "looks.h"
#include "puppets.h"
#include "rtti_peek.h"

namespace wp::plugin::suit {
namespace {

using clock = std::chrono::steady_clock;

constexpr int  kLowCore = 10;        // percent: "running low"
constexpr int  kPieceTries = 3;      // per piece and direction, until its player's list changes
constexpr auto kPieceEvery = std::chrono::milliseconds(1500);
constexpr auto kSettle = std::chrono::seconds(4);       // after a stand-in got into its suit, before pieces are judged
constexpr auto kJetLongest = std::chrono::seconds(45);  // a jetpack can't fire longer than its player has action points

std::atomic<bool>          g_on{true}, g_pieces{true}, g_plate{true}, g_warn{true}, g_jet{true}, g_sound{true};
std::atomic<std::uint32_t> g_soundForm{0x0012440D};  // OBJRocketPackLPM (JetpackThrustSound_DO)
std::atomic<bool>          g_installed{false}, g_active{false}, g_canSuit{false}, g_canSound{false};

// Our own state, for the session thread.
std::mutex               g_mtx;  // g_own, g_ownDirty, g_debug
SuitWear                 g_own;
bool                     g_ownDirty = false;
std::vector<std::string> g_debug;

// Game thread only.
struct Other {
    SuitWear          wear;
    std::string       name;
    RE::Actor*        body = nullptr;
    bool              bodyInSuit = false;
    clock::time_point inSuitSince{}, piecesAt{};
    std::map<std::uint32_t, int> offTries, onTries;   // per piece record
    bool              warnedLow = false, warnedEmpty = false;
    RE::BSSoundHandle sound;
    bool              sounding = false;
    clock::time_point jetSince{};
};
std::map<PlayerId, Other> g_others;
const RE::BGSKeyword*     g_paPiece = nullptr;
clock::time_point         g_readAt{}, g_debugAt{}, g_stillSince{}, g_jetSince{};
bool                      g_haveOwn = false, g_jetWas = false, g_rawLogged = false;
float                     g_lastZ = 0.f;
std::uint64_t             g_takenOff = 0, g_putOn = 0, g_refused = 0, g_soundsStarted = 0, g_soundsFailed = 0, g_jets = 0;
int                       g_logs = 0;

std::string nameOf(std::uint32_t form) {
    auto* f = RE::TESForm::GetFormByID(form);
    const auto name = f ? RE::TESFullName::GetFullName(*f) : std::string_view{};
    return name.empty() ? std::format("{:08X}", form) : std::format("{:08X} '{}'", form, name);
}

std::string listOf(const std::vector<std::uint32_t>& pieces) {
    if (pieces.empty()) return "none";
    std::string out;
    for (const auto p : pieces) out += (out.empty() ? "" : ", ") + nameOf(p);
    return out;
}

const RE::TESObjectARMO* asSuitPiece(std::uint32_t form) {
    auto* f = RE::TESForm::GetFormByID(form);
    auto* armor = f ? f->As<RE::TESObjectARMO>() : nullptr;
    if (!armor || !g_paPiece) return nullptr;
    return static_cast<RE::BGSKeywordForm*>(armor)->HasKeyword(g_paPiece) ? armor : nullptr;
}

std::uint32_t slotsOf(std::uint32_t form) {
    const auto* armor = asSuitPiece(form);
    return armor ? armor->bipedModelData.bipedObjectSlots : 0u;
}

// The power armor pieces an actor wears right now, sorted.
std::vector<std::uint32_t> wornPieces(RE::Actor* actor) {
    std::vector<std::uint32_t> out;
    for (const auto& item : looks::readEquipment(actor).items)
        if (asSuitPiece(item.form)) out.push_back(item.form);
    std::sort(out.begin(), out.end());
    out.erase(std::unique(out.begin(), out.end()), out.end());
    if (out.size() > kMaxSuitPieces) out.resize(kMaxSuitPieces);
    return out;
}

bool inSuit(RE::Actor* actor) { return g_canSuit && actor && RE::PowerArmor::ActorInPowerArmor(*actor); }

// What our own character's suit is like right now.
SuitWear readOwn(RE::PlayerCharacter* player, clock::time_point now) {
    SuitWear w;
    w.inSuit = inSuit(player);
    if (!w.inSuit) {
        anim_events::jetpackOver();
        g_jetWas = false;
        return w;
    }
    if (auto* avs = RE::ActorValue::GetSingleton(); avs && avs->powerArmorBattery) {
        const float raw = player->GetActorValue(*avs->powerArmorBattery);
        if (!g_rawLogged) {
            g_rawLogged = true;
            LOG_I(Sync, "suit: our character is in power armor; the game's fusion core value reads {:.2f} (taken as percent, "
                        "its full value {:.2f})",
                  raw, player->GetPermanentActorValue(*avs->powerArmorBattery));
        }
        if (std::isfinite(raw)) w.core = static_cast<std::uint8_t>(std::clamp(std::lround(raw), 0l, 100l));
    }
    if (g_pieces) w.pieces = wornPieces(player);
    if (g_jet) {
        // Landed (or hovering at a ceiling): the height has not changed for a second.
        const float z = player->data.location.z;
        if (std::fabs(z - g_lastZ) > 3.f) {
            g_lastZ = z;
            g_stillSince = now;
        }
        bool firing = anim_events::jetpackFiring();
        if (firing && !g_jetWas) {
            g_jetSince = now;
            g_stillSince = now;
        }
        if (firing && (now - g_stillSince > std::chrono::seconds(1) || now - g_jetSince > kJetLongest)) {
            anim_events::jetpackOver();
            firing = false;
        }
        g_jetWas = firing;
        w.jet = firing;
    }
    return w;
}

void stopSound(Other& o, const char* why) {
    if (!o.sounding) return;
    o.sounding = false;
    if (g_canSound && o.sound.IsValid()) o.sound.FadeOutAndRelease(250);
    o.sound = {};
    if (g_logs < 400) {
        ++g_logs;
        LOG_I(Sync, "suit: player {}'s jetpack sound stopped ({})", static_cast<int>(o.wear.player), why);
    }
}

void startSound(Other& o, RE::Actor* body) {
    if (o.sounding || !g_sound || !g_canSound) return;
    o.sounding = true;  // one try per burst, whatever comes of it
    auto* form = RE::TESForm::GetFormByID(g_soundForm.load());
    auto* sound = form ? form->As<RE::BGSSoundDescriptorForm>() : nullptr;
    auto* audio = RE::BSAudioManager::GetSingleton();
    auto* node = body->Get3D();
    if (!sound || !audio || !node) {
        ++g_soundsFailed;
        return;
    }
    LOG_I(Sync, "suit: player {}'s jetpack fires; starting thrust sound {:08X} at its stand-in", static_cast<int>(o.wear.player),
          g_soundForm.load());
    RE::BSSoundHandle handle;
    constexpr std::uint32_t kUsage = 0x1A;  // what the game's own "play this sound at that object" passes
    if (!audio->GetSoundHandle(handle, static_cast<RE::BSISoundDescriptor*>(sound), 0.f, kUsage) || !handle.IsValid()) {
        ++g_soundsFailed;
        LOG_W(Sync, "suit: the game gave no handle for sound {:08X}; the jetpack is silent here", g_soundForm.load());
        return;
    }
    handle.SetPosition(body->GetPosition());
    handle.SetObjectToFollow(node);
    if (handle.Play()) ++g_soundsStarted;
    else ++g_soundsFailed;
    o.sound = handle;
}

// The stand-in wears its own game's copy of the frame: bring what is on it in line with
// what its player still wears.
void matchPieces(Other& o, RE::Actor* body) {
    const auto worn = wornPieces(body);
    std::uint32_t playerSlots = 0;
    for (const auto p : o.wear.pieces) playerSlots |= slotsOf(p);
    for (const auto w : worn) {
        if (std::binary_search(o.wear.pieces.begin(), o.wear.pieces.end(), w)) continue;
        if (slotsOf(w) & playerSlots) continue;  // its player wears another piece there: the frames differ, not the wear
        auto& tries = o.offTries[w];
        if (tries >= kPieceTries) continue;
        ++tries;
        const bool ok = wearCarried(body, w, false);
        if (ok) ++g_takenOff;
        else ++g_refused;
        if (g_logs < 400) {
            ++g_logs;
            LOG_I(Sync, "suit: player {} no longer wears a piece where its stand-in has {} (broken or taken off); taken off "
                        "the stand-in, try {}: {}",
                  static_cast<int>(o.wear.player), nameOf(w), tries, ok ? "done" : "REFUSED");
        }
    }
    std::uint32_t wornSlots = 0;
    for (const auto w : worn) wornSlots |= slotsOf(w);
    for (const auto p : o.wear.pieces) {
        if (std::binary_search(worn.begin(), worn.end(), p)) continue;
        if (slotsOf(p) & wornSlots) continue;    // something else of the suit sits there already
        if (!carriesItem(body, p)) continue;     // this game's frame never had it: nothing to put back
        auto& tries = o.onTries[p];
        if (tries >= kPieceTries) continue;
        ++tries;
        const bool ok = wearCarried(body, p, true);
        if (ok) ++g_putOn;
        else ++g_refused;
        if (g_logs < 400) {
            ++g_logs;
            LOG_I(Sync, "suit: player {} wears {} again (repaired or put back); put on its stand-in, try {}: {}",
                  static_cast<int>(o.wear.player), nameOf(p), tries, ok ? "done" : "REFUSED");
        }
    }
}

void warnCore(Other& o) {
    if (!g_warn || !o.wear.inSuit || o.wear.core == kNoCore) {
        if (!o.wear.inSuit) o.warnedLow = o.warnedEmpty = false;
        return;
    }
    const int core = o.wear.core;
    const std::string who = o.name.empty() ? std::format("Player {}", static_cast<int>(o.wear.player)) : o.name;
    if (core > kLowCore + 5) o.warnedLow = o.warnedEmpty = false;  // a fresh core went in
    if (core <= 0 && !o.warnedEmpty) {
        o.warnedEmpty = o.warnedLow = true;
        RE::SendHUDMessage::ShowHUDMessage(std::format("{}'s fusion core is empty", who).c_str(), nullptr, false, true);
        LOG_I(Sync, "suit: player {}'s fusion core is empty; said so on screen", static_cast<int>(o.wear.player));
    } else if (core > 0 && core <= kLowCore && !o.warnedLow) {
        o.warnedLow = true;
        RE::SendHUDMessage::ShowHUDMessage(std::format("{}'s fusion core is running low ({}%)", who, core).c_str(), nullptr, false,
                                           true);
        LOG_I(Sync, "suit: player {}'s fusion core is at {}%; said so on screen", static_cast<int>(o.wear.player), core);
    }
}

void refreshDebug() {
    std::vector<std::string> lines;
    std::string others;
    for (const auto& [id, o] : g_others)
        others += std::format(" [player {}: {}, core {}, {} pieces, jetpack {}{}; stand-in {}]", static_cast<int>(id),
                              o.wear.inSuit ? "in a suit" : "no suit",
                              o.wear.core == kNoCore ? std::string("?") : std::format("{}%", o.wear.core), o.wear.pieces.size(),
                              o.wear.jet ? "firing" : "off", o.sounding ? " (sound on)" : "",
                              !o.body ? "not here" : o.bodyInSuit ? "in its suit" : "not in a suit");
    {
        std::scoped_lock lock(g_mtx);
        lines.push_back(std::format("suit: sync_suit_wear {}, pieces {}, jetpack {}, sound {}; ours: {}, core {}, {} pieces, jetpack "
                                    "{}; others:{}",
                                    g_on.load(), g_pieces.load(), g_jet.load(), g_sound.load() && g_canSound.load(),
                                    g_own.inSuit ? "in a suit" : "no suit",
                                    g_own.core == kNoCore ? std::string("?") : std::format("{}%", g_own.core), g_own.pieces.size(),
                                    g_own.jet ? "firing" : "off", others.empty() ? " none" : others));
    }
    lines.push_back(std::format("suit: pieces taken off stand-ins {}, put back on {}, refused {}; our jetpack fired {} times; "
                                "thrust sounds started {}, failed {}",
                                g_takenOff, g_putOn, g_refused, g_jets, g_soundsStarted, g_soundsFailed));
    std::scoped_lock lock(g_mtx);
    g_debug = std::move(lines);
}

}  // namespace

void configure(const Settings& s) {
    g_on = s.syncSuitWear;
    g_pieces = s.suitPieces;
    g_plate = s.suitCorePlate;
    g_warn = s.suitCoreWarn;
    g_jet = s.syncJetpack;
    g_sound = s.jetpackSound;
    g_soundForm = s.jetpackSoundForm;
}

void install() {
    if (g_installed.exchange(true)) return;
    const auto known = [](const auto& id) { return crash_log::knowsId(id.id()) && rtti::inGameImage(id.address()); };
    g_canSuit = known(RE::ID::PowerArmor::ActorInPowerArmor);
    g_canSound = crash_log::knowsId(RE::ID::BSAudioManager::Singleton.id()) && known(RE::ID::BSAudioManager::GetSoundHandle) &&
                 known(RE::ID::BSSoundHandle::Play) && known(RE::ID::BSSoundHandle::SetObjectToFollow) &&
                 known(RE::ID::BSSoundHandle::SetPosition) && known(RE::ID::BSSoundHandle::FadeOutAndRelease) &&
                 known(RE::ID::BSSoundHandle::IsValid);
    g_paPiece = RE::TESForm::GetFormByEditorID<RE::BGSKeyword>("ArmorTypePower");
    auto* sound = RE::TESForm::GetFormByID(g_soundForm.load());
    LOG_I(Sync, "suit: power armor wear {} (sync_suit_wear = {}; \"in a suit\" can{} be read, armor piece keyword {}); broken "
                "pieces {} (suit_pieces); core on nameplates {} (suit_core_plate), low-core lines {} (suit_core_warn); jetpack {} "
                "(sync_jetpack), its sound {} (jetpack_sound, record {:08X}{}; the game's sound calls are {})",
          g_on.load() ? "shared" : "not shared", g_on.load(), g_canSuit.load() ? "" : " NOT", g_paPiece ? "found" : "NOT found",
          g_pieces.load() ? "taken off stand-ins" : "left alone", g_plate.load() ? "shown" : "not shown",
          g_warn.load() ? "shown" : "not shown", g_jet.load() ? "shared" : "not shared", g_sound.load() ? "played" : "not played",
          g_soundForm.load(), sound && sound->Is(RE::ENUM_FORM_ID::kSNDR) ? "" : ", which is NOT a sound in this game",
          g_canSound.load() ? "known" : "NOT known");
}

std::optional<SuitWear> take() {
    g_active = g_on.load();
    std::scoped_lock lock(g_mtx);
    if (!g_ownDirty) return std::nullopt;
    g_ownDirty = false;
    return g_own;
}

void apply(const SuitWear& wear, const std::string& who) {
    if (!g_on || wear.player == kNoPlayer) return;
    auto& o = g_others[wear.player];
    const bool news = !(o.wear == wear);
    const bool piecesNews = o.wear.pieces != wear.pieces || o.wear.inSuit != wear.inSuit;
    const bool coreOnly = news && !piecesNews && o.wear.jet == wear.jet;
    o.wear = wear;
    std::sort(o.wear.pieces.begin(), o.wear.pieces.end());
    if (!who.empty()) o.name = who;
    if (piecesNews) {
        o.offTries.clear();
        o.onTries.clear();
        o.piecesAt = {};
    }
    if (!g_jet) o.wear.jet = false;
    if (o.wear.jet && o.jetSince == clock::time_point{}) o.jetSince = clock::now();
    if (!o.wear.jet) o.jetSince = {};
    warnCore(o);
    if (news && g_logs < 400) {
        ++g_logs;
        if (coreOnly)
            LOG_D(Sync, "suit: player {}'s fusion core is at {}%", static_cast<int>(wear.player), wear.core);
        else
            LOG_I(Sync, "suit: player {}: {}, core {}, jetpack {}, pieces on the frame: {}", static_cast<int>(wear.player),
                  wear.inSuit ? "in power armor" : "not in power armor",
                  wear.core == kNoCore ? std::string("not known") : std::format("{}%", wear.core), wear.jet ? "firing" : "off",
                  listOf(wear.pieces));
    }
}

void playerLeft(PlayerId id) {
    const auto it = g_others.find(id);
    if (it == g_others.end()) return;
    stopSound(it->second, "its player left");
    g_others.erase(it);
}

int coreOf(PlayerId id) {
    if (!g_on || !g_plate) return -1;
    const auto it = g_others.find(id);
    if (it == g_others.end() || !it->second.wear.inSuit || it->second.wear.core == kNoCore) return -1;
    return it->second.wear.core;
}

void onFrame() {
    if (!g_installed || !g_active || !g_on) return;
    auto* player = RE::PlayerCharacter::GetSingleton();
    if (!player || load_watch::loading()) return;
    const auto now = clock::now();

    // Our own suit, four times a second.
    if (now - g_readAt >= std::chrono::milliseconds(250)) {
        g_readAt = now;
        auto w = readOwn(player, now);
        std::scoped_lock lock(g_mtx);
        if (!g_haveOwn || w.inSuit != g_own.inSuit || w.jet != g_own.jet || w.core != g_own.core || w.pieces != g_own.pieces) {
            const bool coreOnly = g_haveOwn && w.inSuit == g_own.inSuit && w.jet == g_own.jet && w.pieces == g_own.pieces;
            if (w.jet && !g_own.jet) ++g_jets;
            if (!coreOnly && g_logs < 400) {
                ++g_logs;
                LOG_I(Sync, "suit: our character: {}, core {}, jetpack {}, pieces on the frame: {}; the others are told",
                      w.inSuit ? "in power armor" : "not in power armor",
                      w.core == kNoCore ? std::string("not known") : std::format("{}%", w.core), w.jet ? "firing" : "off",
                      listOf(w.pieces));
            }
            g_own = std::move(w);
            g_ownDirty = true;
            g_haveOwn = true;
        }
    }

    // The others: pieces and jetpack sound on their stand-ins.
    const auto bodies = Puppets::get().bodies();
    for (auto& [id, o] : g_others) {
        RE::Actor* body = nullptr;
        for (const auto& [owner, actor] : bodies)
            if (owner == id) body = actor;
        if (body != o.body) {
            // Another body (placed again after a loading screen), or none: start over.
            stopSound(o, "its stand-in is not in our world");
            o.body = body;
            o.bodyInSuit = false;
            o.offTries.clear();
            o.onTries.clear();
        }
        if (!body) continue;
        if (now - o.piecesAt >= kPieceEvery) {
            o.piecesAt = now;
            const bool in = inSuit(body);
            if (in && !o.bodyInSuit) {
                o.inSuitSince = now;
                o.offTries.clear();
                o.onTries.clear();
            }
            o.bodyInSuit = in;
            if (g_pieces && in && o.wear.inSuit && now - o.inSuitSince >= kSettle) matchPieces(o, body);
        }
        const bool jet = o.wear.jet && o.wear.inSuit && now - o.jetSince < kJetLongest;
        if (jet) startSound(o, body);
        else stopSound(o, o.wear.inSuit ? "its player's jetpack is off" : "its player left the suit");
    }

    if (now - g_debugAt >= std::chrono::milliseconds(500)) {
        g_debugAt = now;
        refreshDebug();
    }
}

void clear() {
    g_active = false;
    for (auto& [id, o] : g_others) stopSound(o, "session over");
    g_others.clear();
    g_haveOwn = false;
    g_jetWas = false;
    g_rawLogged = false;
    anim_events::jetpackOver();
    std::scoped_lock lock(g_mtx);
    g_own = {};
    g_ownDirty = false;
}

std::vector<std::string> debugLines() {
    std::scoped_lock lock(g_mtx);
    return g_debug;
}

}  // namespace wp::plugin::suit
