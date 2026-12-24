#include "coop_service.h"
#include "aggro.h"
#include "anim_drive.h"
#include "anim_events.h"
#include "anim_spy.h"
#include "collectibles.h"
#include "quests.h"
#include "rewards.h"
#include "scaling.h"
#include "wp/scaling.h"
#include "containers.h"
#include "doors.h"
#include "crimes.h"
#include "drift_check.h"
#include "locks.h"
#include "vendors.h"
#include "crafting.h"
#include "scenes.h"
#include "talks.h"
#include "switches.h"
#include "settlements.h"
#include "fx.h"
#include "papers.h"
#include "suit.h"
#include "status.h"
#include "combat_fx.h"
#include "gore.h"
#include "legendary.h"
#include "allies.h"
#include "zones.h"
#include "fates.h"
#include "map_markers.h"
#include "saves.h"
#include "votes.h"
#include "workshop.h"
#include "xp.h"
#include "triggers.h"
#include "encounters.h"
#include "destruction.h"
#include "throwables.h"
#include "trade.h"
#include "pings.h"
#include "hazards.h"
#include "shot_sync.h"
#include "radio.h"
#include "furniture.h"
#include "difficulty.h"
#include "load_watch.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <memory>
#include <optional>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#include "diag.h"
#include "dlc.h"
#include "frame_pace.h"
#include "looks.h"
#include "main_thread.h"
#include "npcs.h"
#include "objects.h"
#include "party_life.h"
#include "party_hits.h"
#include "puppets.h"
#include "session_role.h"
#include "steam_net.h"
#include "world_sync.h"
#include "wp/session.h"

namespace wp::plugin {

const char* difficultyName(std::uint8_t d) {
    static constexpr const char* names[] = {"Very Easy", "Easy",     "Normal", "Hard",
                                            "Very Hard", "Survival (legacy)", "Survival"};
    return d < std::size(names) ? names[d] : "Unknown";
}

namespace {

// Our place in the session we were in last (SessionTicket), kept next to the INI so that
// it survives a crash: joining the same session again makes us the same player. Random
// numbers only; nothing in it names anyone.
std::string ticketPath() {
    const std::filesystem::path ini = userIniPath().empty() ? "Data/F4SE/Plugins/WastelandParty.ini" : userIniPath();
    return (ini.parent_path() / "WastelandParty.session").string();
}

void saveTicket(const SessionTicket& t) {
    std::ofstream out(ticketPath(), std::ios::trunc);
    if (!out) {
        LOG_W(Net, "could not write {}: after a crash we would join as a new player", ticketPath());
        return;
    }
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    out << std::format("{:016X} {:016X} {} {}\n", t.session, t.key, static_cast<int>(t.id), now);
    LOG_I(Net, "our place in session {:016X} (player {}) noted in {}", t.session, static_cast<int>(t.id), ticketPath());
}

// The ticket of a session we were in during the last day; anything else is no use.
SessionTicket loadTicket() {
    SessionTicket t;
    std::ifstream in(ticketPath());
    std::string session, key;
    int id = -1;
    long long when = 0;
    if (!(in >> session >> key >> id >> when)) return {};
    try {
        t.session = std::stoull(session, nullptr, 16);
        t.key = std::stoull(key, nullptr, 16);
    } catch (...) {
        return {};
    }
    const auto now = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    if (id < 0 || id >= kMaxPlayers || now - when > 24 * 3600 || now < when) return {};
    t.id = static_cast<PlayerId>(id);
    return t;
}

}  // namespace

struct CoopService::Impl {
    CoopService&      owner;
    Settings          settings;
    std::jthread      worker;
    std::mutex        mtx;
    ActorState        local;          // written by the game thread, read by the worker
    std::atomic<bool> localFresh = false;
    // Read on the game thread with every sample; 255 until the player is loaded.
    std::atomic<std::uint8_t> ownDifficulty = 255;
    // The area our character is in (interior cell, or worldspace outdoors; 0 until known),
    // read on the game thread with every sample and told to the others when it changes.
    std::atomic<std::uint32_t> ownArea = 0;

    // Our own look and gear, read on the game thread when they change (guarded by mtx).
    std::optional<Appearance> pendingLook;
    std::optional<Equipment>  pendingGear;

    // Game-thread only.
    std::vector<std::uint8_t>      lastLookBytes, lastGearBytes;
    // Aim pitch (pitch_when): the camera's up/down angle bends a stand-in's whole upper
    // body, which is right while its player aims a gun and reads as "leaning forward" the
    // rest of the time (first Steam test, Dec 16).
    bool                           ownGunEquipped = false;
    std::vector<bool>              animIsPitch;
    int                            pitchHeld = -1;  // last logged: 1 = held back, 0 = sent
    std::optional<ActorState>      lastLocal;
    // Where our character was in the last few frames (game thread), for its velocity.
    struct PastLocal {
        std::chrono::steady_clock::time_point at;
        Vec3                                  pos;
    };
    std::deque<PastLocal>          pastLocal;
    bool                           holdLocalVel = false;  // this frame came after a long one
    Tick                           nextSelfLog = 0;  // game thread
    std::vector<RE::BSFixedString> animFloats, animBools;  // names from the INI
    std::vector<bool>              animFloatIsInt;
    std::vector<signed char>       animFound, animBoolFound;  // -1 not asked yet, 0 missing, 1 found
    bool                           animLogged = false;

    // The host's NPCs as last read on the game thread, for the worker to send. Shared,
    // so a read that finishes after the session ended has somewhere to put its result.
    struct NpcBox {
        std::mutex                mtx;
        std::vector<npcs::Sample> samples;
        bool                      fresh = false;
    };
    std::shared_ptr<NpcBox> npcBox = std::make_shared<NpcBox>();

    // Worker only.
    bool difficultyWarned = false;
    bool difficultyHeld = false;   // a guest in a session: our game keeps the host's difficulty
    Tick nextDifficultyLook = 0;

    explicit Impl(CoopService& o) : owner(o) {}
    void run(std::stop_token stop);
    void requestLocalSample(NetId avatar, Tick tick);
    void sampleAnimation(RE::PlayerCharacter* player, ActorState& s);
    void watchSlowRun(RE::PlayerCharacter* player, const ActorState& s);
    int  slowRunTicks = 0, slowRunTries = 0;
    Tick slowRunCheckAt = 0;
};

// ---------------------------------------------------------------------------------------
// Lifecycle

CoopService& CoopService::get() {
    static CoopService s;
    return s;
}

CoopService::~CoopService() { stopSession(); }

void CoopService::configure(const Settings& s) {
    std::scoped_lock lock(lifecycle_);
    base_ = s;
    Puppets::get().configure(s);
    npcs::configure(s);
    aggro::configure(s);
    objects::configure(s);
    containers::configure(s);
    collectibles::configure(s);
    quests::configure(s);
    rewards::configure(s);
    doors::configure(s);
    locks::configure(s);
    vendors::configure(s);
    crimes::configure(s);
    talks::configure(s);
    scenes::configure(s);
    crafting::configure(s);
    switches::configure(s);
    fx::configure(s);
    suit::configure(s);
    papers::configure(s);
    status::configure(s);
    combat_fx::configure(s);
    gore::configure(s);
    legendary::configure(s);
    allies::configure(s);
    zones::configure(s);
    fates::configure(s);
    map_markers::configure(s);
    drift_check::configure(s);
    votes::configure(s);
    xp::configure(s);
    destruction::configure(s);
    throwables::configure(s);
    trade::configure(s);
    pings::configure(s);
    hazards::configure(s);
    shot_sync::configure(s);
    workshop::configure(s);
    settlements::configure(s);
    radio::configure(s);
    furniture::configure(s);
    difficulty::configure(s);
    scaling::configure(s);
    world_sync::configure(s);
    party_life::configure(s);
}

void CoopService::start(const Settings& s) {
    if (s.mode != "host" && s.mode != "join") return;
    // Every PC in a session runs High FPS Physics Fix (Nick's decision, Dec 15): each
    // game checks itself, so neither a host nor a guest gets in without it.
    if (const auto why = frame_pace::sessionBlocker(); !why.empty()) {
        LOG_W(Core, "session not started ({}): {}", s.mode, why);
        if (running()) return;  // can't happen: a running session passed this check
        std::scoped_lock l2(shared_);
        status_ = {};
        status_.mode = CoopStatus::Mode::Blocked;
        status_.detail = why;
        return;
    }
    stopSession();
    std::scoped_lock lock(lifecycle_);
    Puppets::get().configure(s);
    npcs::configure(s);
    aggro::configure(s);
    objects::configure(s);
    containers::configure(s);
    collectibles::configure(s);
    quests::configure(s);
    rewards::configure(s);
    doors::configure(s);
    locks::configure(s);
    vendors::configure(s);
    crimes::configure(s);
    talks::configure(s);
    scenes::configure(s);
    crafting::configure(s);
    switches::configure(s);
    fx::configure(s);
    suit::configure(s);
    papers::configure(s);
    status::configure(s);
    combat_fx::configure(s);
    gore::configure(s);
    legendary::configure(s);
    allies::configure(s);
    zones::configure(s);
    fates::configure(s);
    map_markers::configure(s);
    drift_check::configure(s);
    votes::configure(s);
    xp::configure(s);
    destruction::configure(s);
    throwables::configure(s);
    trade::configure(s);
    pings::configure(s);
    hazards::configure(s);
    shot_sync::configure(s);
    workshop::configure(s);
    settlements::configure(s);
    radio::configure(s);
    furniture::configure(s);
    difficulty::configure(s);
    scaling::configure(s);
    world_sync::configure(s);
    party_life::configure(s);
    {
        std::scoped_lock l2(shared_);
        status_ = {};
        status_.mode = s.mode == "host" ? CoopStatus::Mode::Hosting : CoopStatus::Mode::Connecting;
        outbox_.clear();
    }
    impl_ = std::make_unique<Impl>(*this);
    impl_->settings = s;
    impl_->worker = std::jthread([impl = impl_.get()](std::stop_token st) { impl->run(st); });
    LOG_I(Core, "session starting in {} mode (name '{}', address {}, port {}, move {}, gear {}, looks {})", s.mode, s.name,
          s.address, s.port, s.moveMode, s.syncGear, s.syncLooks);
}

void CoopService::remember(const std::string& name, const std::string& address, std::uint16_t port) {
    const std::string kIni = userIniPath().empty() ? "Data/F4SE/Plugins/WastelandParty.ini" : userIniPath();
    std::scoped_lock lock(lifecycle_);
    const std::string n = name.substr(0, 32);
    if (!n.empty() && n != base_.name) {
        base_.name = n;
        saveSetting(kIni, "name", n);
        LOG_I(Ui, "character name set to '{}' (saved to {})", n, kIni);
    }
    if (!address.empty() && address != base_.address) {
        base_.address = address;
        saveSetting(kIni, "address", address);
        LOG_I(Ui, "join address set to {} (saved to {})", address, kIni);
    }
    if (port && port != base_.port) {
        base_.port = port;
        saveSetting(kIni, "port", std::to_string(port));
        LOG_I(Ui, "host port set to {} (saved to {})", port, kIni);
    }
}

void CoopService::host(std::uint16_t port, const std::string& name) {
    Settings s = settings();
    s.mode = "host";
    s.port = port;
    if (!name.empty()) s.name = name.substr(0, 32);
    start(s);
}

void CoopService::join(const std::string& address, const std::string& name) {
    Settings s = settings();
    s.mode = "join";
    s.address = address;
    if (!name.empty()) s.name = name.substr(0, 32);
    start(s);
}

void CoopService::joinProblem(const std::string& text) {
    LOG_W(Core, "join problem shown to the player: {}", text);
    addChatLine("* " + text);
    main_thread::post([text] { RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true); });
    if (running()) return;  // a session of our own goes on; the message is in the chat
    std::scoped_lock lock(shared_);
    status_ = {};
    status_.mode = CoopStatus::Mode::Rejected;
    status_.detail = text;
}

void CoopService::stop() {
    stopSession();
    main_thread::post([] { steam::leaveLobby(); });
}

void CoopService::stopSession() {
    std::unique_ptr<Impl> old;
    {
        std::scoped_lock lock(lifecycle_);
        old = std::move(impl_);
    }
    if (!old) return;
    old->worker.request_stop();
    if (old->worker.joinable()) old->worker.join();
    {
        std::scoped_lock l2(shared_);
        status_.mode = CoopStatus::Mode::Off;
        status_.party.clear();
    }
    LOG_I(Core, "session stopped");
}

bool CoopService::running() const {
    std::scoped_lock lock(lifecycle_);
    return impl_ != nullptr;
}

void CoopService::sendChat(const std::string& text) {
    if (text.empty()) return;
    std::scoped_lock lock(shared_);
    outbox_.push_back(text.substr(0, 200));
}

CoopStatus CoopService::status() const {
    std::scoped_lock lock(shared_);
    CoopStatus s = status_;
    s.chat = chatLog_;
    return s;
}

void CoopService::publishStatus(CoopStatus s) {
    std::scoped_lock lock(shared_);
    s.chat.clear();
    status_ = std::move(s);
}

void CoopService::addChatLine(std::string line) {
    std::scoped_lock lock(shared_);
    chatLog_.push_back(std::move(line));
    if (chatLog_.size() > 100) chatLog_.erase(chatLog_.begin(), chatLog_.begin() + 20);
}

std::vector<std::string> CoopService::takeOutgoingChat() {
    std::scoped_lock lock(shared_);
    return std::exchange(outbox_, {});
}

// ---------------------------------------------------------------------------------------
// Game thread: reading the local player

// Reads the configured behavior graph variables from the player. Names that the graph
// lacks read as 0. The first call logs which names exist, to help pick the right ones.
void CoopService::Impl::sampleAnimation(RE::PlayerCharacter* player, ActorState& s) {
    if (animFloats.empty() && animBools.empty()) {
        for (const auto& n : settings.animFloats)
            if (animFloats.size() < static_cast<std::size_t>(kMaxAnimFloats)) {
                const bool isInt = n.rfind("int:", 0) == 0;  // "int:Name": an int variable, sent as a number
                animFloats.emplace_back(isInt ? n.c_str() + 4 : n.c_str());
                animFloatIsInt.push_back(isInt);
            }
        for (const auto& n : settings.animBools)
            if (animBools.size() < 32) animBools.emplace_back(n.c_str());
        animFound.assign(animFloats.size(), -1);
        animBoolFound.assign(animBools.size(), -1);
        for (const auto& n : animFloats) animIsPitch.push_back(_strnicmp(n.c_str(), "Pitch", 5) == 0);
    }
    // Whether our look up/down goes out as the stand-in's aim.
    bool sendPitch = true;
    const bool drawn = player->weaponState != RE::WEAPON_STATE::kSheathed;
    if (settings.pitchWhen == "never") sendPitch = false;
    else if (settings.pitchWhen == "drawn") sendPitch = drawn;
    else if (settings.pitchWhen != "always") sendPitch = drawn && ownGunEquipped;  // "gun"
    if (pitchHeld != static_cast<int>(!sendPitch)) {
        pitchHeld = static_cast<int>(!sendPitch);
        LOG_D(Anim, "aim pitch is {} (pitch_when = {}; weapon drawn {}, a gun equipped {})",
              sendPitch ? "sent: our stand-ins aim up and down with our view" : "held back: our stand-ins stand upright",
              settings.pitchWhen, drawn, ownGunEquipped);
    }
    // Each name is logged when it is first asked for and again whenever it appears or
    // disappears: the player's graph changes with the camera (first or third person).
    // A name missing under its own type is tried under the others, to catch a wrong
    // "int:" mark in the INI.
    const auto otherTypes = [player](const RE::BSFixedString& name, int skip) {
        std::string found;
        float f = 0;
        std::int32_t n = 0;
        bool b = false;
        if (skip != 0 && player->GetGraphVariableImplFloat(name, f)) found += std::format(" a float of that name exists ({:.1f})", f);
        if (skip != 1 && player->GetGraphVariableImplInt(name, n)) found += std::format(" an int of that name exists ({})", n);
        if (skip != 2 && player->GetGraphVariableImplBool(name, b)) found += std::format(" a bool of that name exists ({})", b);
        return found;
    };
    s.animCount = static_cast<std::uint8_t>(animFloats.size());
    for (std::size_t i = 0; i < animFloats.size(); ++i) {
        float v = 0.f;
        bool ok = false;
        if (animFloatIsInt[i]) {
            std::int32_t n = 0;
            ok = player->GetGraphVariableImplInt(animFloats[i], n);
            v = static_cast<float>(n);
            s.animStepped |= std::uint64_t{1} << i;
        } else {
            ok = player->GetGraphVariableImplFloat(animFloats[i], v);
        }
        s.anim[i] = ok ? v : 0.f;
        if (!sendPitch && animIsPitch[i]) s.anim[i] = 0.f;
        if (animFound[i] != static_cast<signed char>(ok)) {
            animFound[i] = static_cast<signed char>(ok);
            LOG_I(Anim, "anim {} {} {} (now {:.1f}){}", animFloatIsInt[i] ? "int" : "float", animFloats[i].c_str(),
                  ok ? "found" : "MISSING", v, ok ? std::string() : otherTypes(animFloats[i], animFloatIsInt[i] ? 1 : 0));
        }
    }
    for (std::size_t i = 0; i < animBools.size(); ++i) {
        bool v = false;
        const bool ok = player->GetGraphVariableImplBool(animBools[i], v);
        if (ok && v) s.animBools |= std::uint32_t{1} << i;
        if (animBoolFound[i] != static_cast<signed char>(ok)) {
            animBoolFound[i] = static_cast<signed char>(ok);
            LOG_I(Anim, "anim bool {} {} (now {}){}", animBools[i].c_str(), ok ? "found" : "MISSING", v,
                  ok ? std::string() : otherTypes(animBools[i], 2));
        }
    }
    animLogged = true;
}

// The player's speed multiplier (0), action points (1) or carry weight (2), for the
// log: retest 10 had Nick's own character stuck at a slow jog after holstering.
static float ownValue(RE::PlayerCharacter* player, int which) {
    auto* avs = RE::ActorValue::GetSingleton();
    if (!avs || !player) return -1.f;
    auto* info = which == 0 ? avs->speedMult : which == 1 ? avs->actionPoints : avs->carryWeight;
    return info ? player->GetActorValue(*info) : -1.f;
}

// Retests 7, 10 and 11: with the weapon put away, Nick's own character only jogged
// (115 to 155 instead of 351), the game sent it 'Jog' and 'Walk', and sprint did nothing;
// with the weapon out everything was normal. Its speed multiplier, action points and
// carry weight were fine. The test character was made by skipping the intro, and the
// pre-war part of the intro gives the player a casual walk for exactly that state, so
// the lead is an animation set (archetype) that was never reset. When the pattern shows
// (running, weapon away, not sneaking, 60 to 200 units a second for two seconds) the
// animation set is reset once, and the log says whether the speed recovered. Retests 12
// and 13 confirmed it (153 to 508, 126 to 378). Any direction counts: the first version
// asked for "straight ahead" by the character's heading, which third person doesn't
// give, so there the reset never came (retest 13). Loaded saves now also get the reset
// up front (Puppets::resetPlayerAnimSoon); this watcher is the backup.
void CoopService::Impl::watchSlowRun(RE::PlayerCharacter* player, const ActorState& s) {
    if (!settings.fixSlowRun || slowRunTries >= 2) return;
    const float speed = std::hypot(s.vel.x, s.vel.y);
    const bool runFlag = (static_cast<unsigned>(player->moveMode) & 0x80u) != 0;
    const bool sprintFlag = (static_cast<unsigned>(player->moveMode) & 0x100u) != 0;
    const bool away = player->weaponState == RE::WEAPON_STATE::kSheathed;
    if (slowRunCheckAt > 0 && s.tick >= slowRunCheckAt && runFlag && away && speed > 50.f) {
        slowRunCheckAt = 0;
        LOG_I(Core, "slow run: after the reset our character runs at {:.0f} with the weapon away ({})", speed,
              speed > 250.f ? "fixed" : "NOT fixed, the cause is something else");
    }
    const bool pattern = runFlag && !sprintFlag && away && !(s.flags & ActorFlags::kSneaking) && speed > 60.f &&
                         speed < 200.f && ownValue(player, 0) > 95.f;
    slowRunTicks = pattern ? slowRunTicks + 1 : 0;
    if (slowRunTicks < 2 * kTickRate || slowRunCheckAt > 0) return;
    slowRunTicks = 0;
    ++slowRunTries;
    const bool sent = resetAnimArchetype(player);
    slowRunCheckAt = s.tick + 3 * kTickRate;
    LOG_W(Core, "slow run: our character runs at only {:.0f} with the weapon away (speed multiplier {:.0f}); "
                "resetting its animation set (try {}): {}",
          speed, ownValue(player, 0), slowRunTries, sent ? "call sent" : "call REFUSED");
}

// Queues a read of the player's state on the game thread.
void CoopService::Impl::requestLocalSample(NetId avatar, Tick tick) {
    main_thread::post([this, avatar, tick] {
        auto* player = RE::PlayerCharacter::GetSingleton();
        if (!player || !player->parentCell) return;  // main menu or loading
        ownDifficulty = static_cast<std::uint8_t>(player->GetDifficultyLevel());
        if (const auto area = areaOf(player)) ownArea = area;
        if (settings.animSync && settings.animEvents) anim_events::ensureHooked(player);
        anim_events::watchSneak(player, party_life::isDown(), settings.fixStuckSneak);
        const auto p = player->GetPosition();

        ActorState s;
        s.id = avatar;
        s.tick = tick;
        s.pos = {p.x, p.y, p.z};
        s.yaw = player->data.angle.z;

        // Velocity: how far we got over the last eighth of a second of real time. It was
        // the step since the previous sample divided by one tick, but samples are taken
        // when a frame runs, not on the tick: after a frame that took long, two or three
        // samples see the same position and said "standing still" in the middle of a run
        // (retest 13: the other side's copy dropped to its standing gait about every
        // three seconds, and while sneaking its feet then stayed still), and the one
        // before them saw several ticks of movement as one.
        const auto sampledAt = std::chrono::steady_clock::now();
        if (lastLocal && tick > lastLocal->tick) {
            const Vec3 step = s.pos - lastLocal->pos;
            const float dist = std::sqrt(step.x * step.x + step.y * step.y + step.z * step.z);
            if (dist > SnapshotBuffer::kSnapDistance) {
                s.flags |= ActorFlags::kTeleported;  // load door, fast travel, coc
                pastLocal.clear();
            }
        }
        while (!pastLocal.empty() && sampledAt - pastLocal.front().at > std::chrono::milliseconds(125) &&
               (pastLocal.size() > 1 && sampledAt - pastLocal[1].at >= std::chrono::milliseconds(60)))
            pastLocal.pop_front();
        if (!pastLocal.empty()) {
            const float dt = std::chrono::duration<float>(sampledAt - pastLocal.front().at).count();
            const float sinceFrame = std::chrono::duration<float>(sampledAt - pastLocal.back().at).count();
            // Right after a long frame the position may not have caught up yet: this
            // frame's samples keep the last velocity, the next frame measures across it.
            // Never two frames in a row, so a slow PC still gets measured.
            if (sinceFrame > 0.003f) holdLocalVel = sinceFrame > 0.07f && sinceFrame < 0.5f && !holdLocalVel;
            if (holdLocalVel && lastLocal) s.vel = lastLocal->vel;
            else if (dt >= 0.02f && dt < 0.5f) s.vel = (s.pos - pastLocal.front().pos) * (1.f / dt);
            else if (dt < 0.02f && lastLocal) s.vel = lastLocal->vel;  // nothing older yet: keep what we had
        }
        // One entry per frame: samples taken in the same frame add nothing.
        if (pastLocal.empty() || sampledAt - pastLocal.back().at > std::chrono::milliseconds(3))
            pastLocal.push_back({sampledAt, s.pos});
        if (pastLocal.size() > 32) pastLocal.pop_front();
        const float speed = std::sqrt(s.vel.x * s.vel.x + s.vel.y * s.vel.y);
        s.locomotion = speed < 15.f ? 0 : speed < 160.f ? 1 : speed < 420.f ? 2 : 3;
        // Sprinting from the game's own flag when our animation has it (speed alone
        // also says "sprint" for a fast fall or a power armor run).
        static const RE::BSFixedString kIsSprinting("IsSprinting");
        if (bool sprinting = false; player->GetGraphVariableImplBool(kIsSprinting, sprinting) && s.locomotion > 0)
            s.locomotion = sprinting ? 3 : (s.locomotion > 2 ? 2 : s.locomotion);
        anim_spy::setPlayerRace(player->race);

        if (player->IsSneaking()) s.flags |= ActorFlags::kSneaking;
        if (player->GetWeaponMagicDrawn()) s.flags |= ActorFlags::kWeaponDrawn;
        if (party_life::isDown()) s.flags |= ActorFlags::kDowned;   // out of health, waiting for a stimpak
        // The crafting station, chair or bed we are using: the others put our stand-in into theirs.
        if (furniture::syncOn() || furniture::lockOn()) {
            const auto seat = furniture::own();
            s.furniture = seat.ref;
            s.furnitureBase = seat.base;
        }
        // The power armor we are in or getting into: the others put our stand-in into their
        // copy of that frame (and nobody else can take it). Same fields, kPowerArmor set.
        if (furniture::powerArmorOn()) {
            if (const auto suit = furniture::ownSuit(); suit.ref) {
                s.furniture = suit.ref;
                s.furnitureBase = suit.base;
                s.flags |= ActorFlags::kPowerArmor;
            }
        }

        if (settings.animSync) sampleAnimation(player, s);

        s.health = 1.0f;
        if (auto* avs = RE::ActorValue::GetSingleton(); avs && avs->health) {
            const float maxHp = player->GetPermanentActorValue(*avs->health);
            if (maxHp > 0.f) s.health = std::clamp(player->GetActorValue(*avs->health) / maxHp, 0.f, 1.f);
        }
        LOG_T(Move, "local tick {} pos ({:.0f}, {:.0f}, {:.0f}) yaw {:.2f} vel ({:.0f}, {:.0f}) loco {} flags {:02X} "
                    "hp {:.2f} cell {:08X}",
              tick, s.pos.x, s.pos.y, s.pos.z, s.yaw, s.vel.x, s.vel.y, s.locomotion, s.flags, s.health,
              player->parentCell->GetFormID());
        if (lastLocal && (lastLocal->flags & ActorFlags::kSneaking) != (s.flags & ActorFlags::kSneaking))
            LOG_D(Anim, "we {} sneaking", (s.flags & ActorFlags::kSneaking) ? "started" : "stopped");
        if (lastLocal && (lastLocal->flags & ActorFlags::kWeaponDrawn) != (s.flags & ActorFlags::kWeaponDrawn))
            LOG_D(Anim, "we {} our weapon", (s.flags & ActorFlags::kWeaponDrawn) ? "drew" : "put away");
        if (s.flags & ActorFlags::kTeleported) LOG_D(Move, "we moved far in one step (load door, fast travel?)");
        // What we send, every 5 s, so the other side's log can be checked against it.
        if (tick >= nextSelfLog) {
            nextSelfLog = tick + 5 * kTickRate;
            if (settings.animSync) {
                std::string values;
                // Only what isn't zero: the list is long and mostly zeros.
                for (std::size_t i = 0; i < animFloats.size(); ++i)
                    if (s.anim[i] != 0.f) values += std::format("{}={:.1f}, ", animFloats[i].c_str(), s.anim[i]);
                for (std::size_t i = 0; i < animBools.size(); ++i)
                    if ((s.animBools >> i) & 1u) values += std::format("{}=1, ", animBools[i].c_str());
                LOG_D(Anim, "our animation values (not zero): {}", values.empty() ? "none" : values);
            }
            // The 3D's own position as a cross-check: in the first two-PC test the host's
            // reference position never changed although Nick walked (over Remote Desktop).
            RE::NiPoint3 world{};
            const auto* root = player->Get3D();
            if (root) world = root->world.translate;
            const auto* ui = RE::UI::GetSingleton();
            LOG_D(Move, "we are at ({:.0f}, {:.0f}, {:.0f}) heading {:.2f}, speed {:.0f}, loco {}, flags {:02X}, "
                        "graph Speed {:.0f}, cell {:08X}, 3D at {}({:.0f}, {:.0f}, {:.0f}), menu mode {} "
                        "(avatar {}, tick {}); our state: {}; speed mult {:.0f}, action points {:.0f}, carry weight "
                        "{:.0f}",
                  s.pos.x, s.pos.y, s.pos.z, s.yaw, std::hypot(s.vel.x, s.vel.y), s.locomotion, s.flags,
                  s.animCount > 0 ? s.anim[0] : -1.f, player->parentCell->GetFormID(), root ? "" : "(no 3D) ",
                  world.x, world.y, world.z, ui ? static_cast<long long>(ui->menuMode) : -1LL, avatar, tick,
                  anim_spy::actorState(player), ownValue(player, 0), ownValue(player, 1), ownValue(player, 2));
        }
        watchSlowRun(player, s);
        lastLocal = s;

        // Look and gear: checked every half second and second, sent only when changed.
        std::optional<Appearance> look;
        std::optional<Equipment> gear;
        if (settings.syncGear && tick % (kTickRate / 2) == 0) {
            auto e = looks::readEquipment(player);
            auto bytes = encode(e);
            if (bytes != lastGearBytes) {
                lastGearBytes = std::move(bytes);
                LOG_I(Gear, "our gear changed ({} items equipped)", e.items.size());
                ownGunEquipped = false;
                for (const auto& it : e.items) {
                    auto* weapon = RE::TESForm::GetFormByID<RE::TESObjectWEAP>(it.form);
                    if (weapon && weapon->IsGunWeapon()) ownGunEquipped = true;
                }
                if (diag::on(diag::Cat::Gear, LogLevel::Debug))
                    for (const auto& it : e.items) LOG_D(Gear, "  our gear {:08X} ({} mods)", it.form, it.mods.size());
                gear = std::move(e);
            }
        }
        if (settings.syncLooks && tick % kTickRate == 0) {
            auto a = looks::readAppearance(player);
            auto bytes = encode(a);
            if (bytes != lastLookBytes) {
                lastLookBytes = std::move(bytes);
                LOG_I(Looks, "our look changed ({}, {} head parts, {} morphs)", a.female ? "female" : "male",
                      a.headParts.size(), a.morphSliders.size());
                if (auto* npc = player->GetNPC()) LOG_D(Looks, "our head parts: {}", looks::describeHeadParts(npc->GetHeadParts()));
                look = std::move(a);
            }
        }

        std::scoped_lock lock(mtx);
        local = s;
        localFresh = true;
        if (look) pendingLook = std::move(look);
        if (gear) pendingGear = std::move(gear);
    });
}

// ---------------------------------------------------------------------------------------
// Worker thread: the session

void CoopService::Impl::run(std::stop_token stop) {
    // Steam's relay and direct IP side by side: a host takes guests from both, and a
    // guest's address picks one ("steam:<id>" from an invite, else host:port).
    const auto makeNet = []() -> std::unique_ptr<ITransport> {
        if (auto steamNet = steam::netAvailable() ? steam::makeSteamTransport() : nullptr) {
            std::vector<TransportRoute> routes;
            routes.push_back({steam::kAddressPrefix, std::move(steamNet)});
            routes.push_back({"", makeEnetTransport()});
            return makeMultiTransport(std::move(routes));
        }
        return makeEnetTransport();
    };
    std::unique_ptr<ITransport> net = makeNet();
    SessionConfig cfg;
    // Dropping out and coming back; a session that goes on without its first host.
    cfg.rejoinFor = static_cast<Tick>(std::clamp(settings.rejoinSeconds, 0, 3600)) * kTickRate;
    cfg.handover = settings.hostHandover;
    cfg.takeoverAfter = static_cast<Tick>(std::clamp(settings.handoverWaitSeconds, 5, 600)) * kTickRate;
    cfg.listenPort = settings.port;
    SessionTicket savedTicket = loadTicket();
    if (settings.mode == "join" && savedTicket.valid()) {
        cfg.rejoinSession = savedTicket.session;
        cfg.rejoinKey = savedTicket.key;
        cfg.rejoinWas = savedTicket.id;
        LOG_I(Net, "we were player {} in session {:016X} within the last day: if this host runs that session, we are "
                   "the same player again",
              static_cast<int>(savedTicket.id), savedTicket.session);
    }
    cfg.playerName = settings.name;
    cfg.voteLimit = static_cast<Tick>(std::clamp(settings.voteSeconds, 10, 600)) * kTickRate;
    cfg.snapshotRepeat = std::clamp(settings.snapshotRepeat, 0, 3);
    cfg.eventRepeat = std::clamp(settings.eventRepeat, 0, 3);
    cfg.timeSkipNeedsAll = settings.partySleep != 0;
    {
        // How far in the past the others are shown: the INI gives milliseconds.
        const double tickMs = 1000.0 / kTickRate;
        const double lo = std::clamp(static_cast<double>(settings.playbackDelayMs), 0.0, 500.0) / tickMs;
        const double hi = std::clamp(static_cast<double>(settings.playbackDelayMaxMs), 0.0, 2000.0) / tickMs;
        SnapshotBuffer::setDelay(lo, 2.0, (std::max)(lo, hi));
        LOG_I(Net, "network: {} ticks a second; each packet repeats an actor's last {} updates; each action is sent {} "
                   "more times at once; others are shown {:.0f} ms in the past on a steady link (up to {:.0f} ms), "
                   "actions {} their moment",
              kTickRate, cfg.snapshotRepeat, cfg.eventRepeat, lo * tickMs, (std::max)(lo, hi) * tickMs,
              settings.eventTiming ? "wait for" : "don't wait for");
    }
    if (const auto d = ownDifficulty.load(); d != 255) cfg.difficulty = d;
    // Later: fill gameVersion from REL::Module and loadOrderHash from the data handler.

    cfg.loadOrderHash = 0;  // the join check doesn't compare load orders (diag logs the hash)
    // Our plugins: the host sends its list to every guest, which matches record ids by
    // plugin name. The official DLC are compared on joining (dlc_rule).
    cfg.loadOrder = dlc::loadOrder();
    cfg.dlcRule = static_cast<DlcRule>(std::clamp(settings.dlcRule, 0, 2));
    LOG_I(Net, "dlc: ours: {}; as a host, dlc_rule = {} ({})", dlcList(dlc::mask()), settings.dlcRule,
          cfg.dlcRule == DlcRule::Same ? "guests need the same DLC"
          : cfg.dlcRule == DlcRule::HostsDlc ? "guests need every DLC we have and may have more"
                                             : "anyone may join");
    LOG_I(Net, "transport: {}; our load order hash {:016X} (logged, not enforced)",
          steam::netAvailable() ? "Steam relay + direct IP" : "direct IP only", diag::loadOrderHash());

    std::unordered_map<PlayerId, std::string> names;  // for chat lines
    SessionCallbacks cb;
    cb.onLog = [](LogLevel l, const std::string& text) {
        if (diag::on(diag::Cat::Net, l)) diag::write(diag::Cat::Net, l, text);
    };
    cb.onPacket = [](const PacketTrace& t) {
        LOG_T(Net, "{} player {} {} {} bytes{}", t.outgoing ? "out" : "in ", static_cast<int>(t.player),
              msgTypeName(t.type), t.bytes,
              t.outgoing ? (t.channel == Channel::Reliable ? " reliable" : " unreliable") : "");
    };
    cb.onPlayerJoined = [this](const PlayerInfo& p, NetId av) {
        LOG_I(Net, "{} joined as player {} (avatar {})", p.name, static_cast<int>(p.id), av);
        owner.addChatLine(std::format("* {} joined", p.name));
        main_thread::postKeep([] {
            objects::playerJoined();
            containers::playerJoined();
        });
    };
    std::unordered_map<PlayerId, std::uint32_t> areas;  // where each other player's character is
    // Host: a guest is past a loading screen and asked how the world stands. The session told
    // it what it keeps; our game tells the containers and loose objects around the players again.
    cb.onCatchUp = [](PlayerId p) {
        LOG_I(Net, "player {} is past a loading screen; telling it again how the world stands", static_cast<int>(p));
        main_thread::postKeep([p] {
            containers::catchUp(static_cast<int>(p));
            objects::playerJoined("a guest is past a loading screen");
        });
    };
    cb.onPlayerLeft = [this, &areas, &names](PlayerId id) {
        areas.erase(id);
        main_thread::postKeep([id] {
            fx::playerLeft(id);
            suit::playerLeft(id);
            status::playerLeft(id);
        });
        LOG_I(Net, "player {} left", static_cast<int>(id));
        const auto it = names.find(id);
        owner.addChatLine(it != names.end() ? std::format("* {} left", it->second)
                                            : std::format("* player {} left", static_cast<int>(id)));
    };
    // Why we could not join, shown in the Co-op window, the chat and as a message on screen:
    // a failed join must never look like "connecting" (fourth Steam test).
    std::string rejectText;
    const auto sayOnScreen = [this](const std::string& text) {
        owner.addChatLine("* " + text);
        main_thread::post([text] { RE::SendHUDMessage::ShowHUDMessage(text.c_str(), nullptr, false, true); });
    };
    // Guest: the connection to the host broke and we are trying to get back in; or we are back.
    cb.onLink = [sayOnScreen](bool lost, bool moved) {
        sayOnScreen(lost    ? "Connection to the host lost. Trying to get back in..."
                    : moved ? "Back in the session. It has a new host."
                            : "Back in the session.");
    };
    cb.onRejected = [&rejectText, sayOnScreen](const Reject& r) {
        switch (r.reason) {
            case RejectReason::ProtocolMismatch:
            case RejectReason::ModVersionMismatch:
                rejectText = std::format("Could not join: the host runs another version of WastelandParty ({}). Both players "
                                         "need the same version; update the mod with the launcher.",
                                         r.detail);
                break;
            case RejectReason::DlcMismatch:
                rejectText = std::format("Could not join: {}. Both players need the same DLC installed, or the host can "
                                         "allow it with dlc_rule in WastelandParty.ini.",
                                         r.detail);
                break;
            default:
                rejectText = std::format("Could not join: {}{}{}.", toString(r.reason), r.detail.empty() ? "" : ": ", r.detail);
                break;
        }
        LOG_W(Net, "rejected: {} {}; shown to the player as: {}", toString(r.reason), r.detail, rejectText);
        sayOnScreen(rejectText);
    };
    // Host: someone was turned away. The host should know, and whom to tell to update.
    cb.onRefused = [sayOnScreen](const std::string& name, const Reject& r) {
        const std::string who = name.empty() ? "A player" : name;
        const bool version = r.reason == RejectReason::ProtocolMismatch || r.reason == RejectReason::ModVersionMismatch;
        const auto text = r.reason == RejectReason::DlcMismatch
                              ? std::format("{} could not join: they don't have the same DLC as you (told them: {}). "
                                            "dlc_rule in WastelandParty.ini decides who may join.",
                                            who, r.detail)
                          : version ? std::format("{} could not join: they run another version of WastelandParty ({}). Both "
                                                "players need the same version.",
                                                who, r.detail)
                                  : std::format("{} could not join: {}{}{}.", who, toString(r.reason),
                                                r.detail.empty() ? "" : ": ", r.detail);
        LOG_W(Net, "turned away '{}': {} {}; shown to the host as: {}", name, toString(r.reason), r.detail, text);
        sayOnScreen(text);
    };
    // Host: which reference each net id stands for, for hits that guests report.
    std::unordered_map<NetId, std::uint32_t> npcRefs;
    NetId ownAvatar = kInvalidNetId;  // refreshed every tick
    cb.onHit = [&npcRefs, &ownAvatar](const HitEvent& h) {
        // Us, hit in the host's world (it measured the damage on our stand-in there).
        if (h.target == ownAvatar && ownAvatar != kInvalidNetId) {
            main_thread::post([points = h.damage] { npcs::hurtPlayer(points); });
            return;
        }
        const auto ref = npcRefs.find(h.target);
        if (ref == npcRefs.end()) return;
        main_thread::post([form = ref->second, fraction = h.damage, attacker = h.attacker] {
            npcs::applyHit(form, fraction, attacker);
        });
    };
    // Loose objects another player's game is moving (see objects.h).
    PlayerId ownPlayer = kNoPlayer;  // refreshed every tick
    cb.onObjects = [&ownPlayer](const std::vector<ObjectState>& objs, bool rest) {
        // Where an object came to rest is said once: kept while the game is paused.
        auto job = [objs, rest, we = ownPlayer] { objects::apply(objs, rest, we); };
        if (rest) main_thread::postKeep(std::move(job));
        else main_thread::post(std::move(job));
    };
    cb.onObjectGone = [&ownPlayer](const ObjectGone& g) {
        main_thread::postKeep([g, we = ownPlayer] { objects::gone(g, we); });
    };
    // What another player took out of or put into a container (see containers.h).
    cb.onContainer = [](const ContainerChange& c) { main_thread::postKeep([c] { containers::apply(c); }); };
    cb.onContents = [](const ContainerContents& c) { main_thread::postKeep([c] { containers::applyContents(c); }); };
    // A magazine or bobblehead another player collected: ours too (see collectibles.h).
    cb.onCollected = [&names](const Collected& g) {
        std::string who;
        if (g.player != kNoPlayer) {
            const auto it = names.find(g.player);
            who = it != names.end() ? it->second : std::format("Player {}", static_cast<int>(g.player));
        }
        main_thread::postKeep([g, who] { collectibles::apply(g, who); });
    };
    cb.onOpenState = [](const OpenState& o) { main_thread::postKeep([o] { doors::apply(o); }); };
    cb.onPartyScaling = [this](const PartyScaling& r) {
        scaling::sessionRules(r, false);
        const wp::scaling::Rules rules = wp::scaling::clamped({r.healthStep, r.damageStep, r.legendaryStep, r.rangeMeters});
        if (rules.on())
            owner.addChatLine(std::format("* Co-op: enemies scale with the party. Each extra player nearby gives them "
                                          "{}% more health and {}% more damage.",
                                          rules.healthStep, rules.damageStep));
    };
    cb.onLockState = [](const LockState& l) { main_thread::postKeep([l] { locks::apply(l); }); };
    cb.onFactionState = [](const FactionState& f) { main_thread::postKeep([f] { crimes::apply(f); }); };
    // Talks, scripted scenes and crafting (talks.h, scenes.h, crafting.h).
    cb.onStory = [&names](const StoryEvent& e) {
        std::string who;
        if (e.player != kNoPlayer) {
            const auto it = names.find(e.player);
            who = it != names.end() ? it->second : std::format("Player {}", static_cast<int>(e.player));
        }
        main_thread::postKeep([e, who] {
            if (e.kind == StoryKind::Scene) scenes::apply(e);
            else if (e.kind == StoryKind::Made) crafting::apply(e, who.empty() ? std::string("Another player") : who);
            else talks::apply(e, who);
        });
    };
    // A trap, a mine, a switch, a turret or a fixture switched in another player's game (switches.h).
    cb.onWorldSwitch = [](const WorldSwitch& w) { main_thread::postKeep([w] { switches::apply(w); }); };
    // Another player's light, chems and slowed time; limbs off; the host's legendary mutated.
    cb.onPlayerFx = [](const PlayerFx& f) { main_thread::postKeep([f] { fx::apply(f); }); };
    // Another player's power armor wear; a holotape or note another player found or plays.
    cb.onSuitWear = [&names](const SuitWear& w) {
        const auto it = names.find(w.player);
        std::string who = it != names.end() ? it->second : std::string();
        main_thread::postKeep([w, who] { suit::apply(w, who); });
    };
    cb.onPaper = [&names](const Paper& p) {
        std::string who;
        if (p.player != kNoPlayer) {
            const auto it = names.find(p.player);
            who = it != names.end() ? it->second : std::format("Player {}", static_cast<int>(p.player));
        }
        main_thread::postKeep([p, who] { papers::apply(p, who); });
    };
    cb.onLimbsOff = [](const LimbsOff& l) { main_thread::postKeep([l] { gore::apply(l); }); };
    // Another player's crippled limbs, radiation, addictions, illnesses and perks (status.h);
    // its stagger or knockdown, a perk of its that went off, what its hit set off (combat_fx.h).
    cb.onPlayerStatus = [](const PlayerStatus& st) { main_thread::postKeep([st] { status::apply(st); }); };
    cb.onCombatFx = [&names](const CombatFx& f) {
        const auto it = names.find(f.player);
        std::string who = it != names.end() ? it->second : std::format("Player {}", static_cast<int>(f.player));
        main_thread::postKeep([f, who = std::move(who)] { combat_fx::apply(f, who); });
    };
    cb.onMutation = [](const Mutation& m) { main_thread::postKeep([m] { legendary::apply(m); }); };
    cb.onAllyEvent = [](const AllyEvent& e) { main_thread::postKeep([e] { allies::apply(e); }); };
    // The host's enemy levels, area clocks and cleared places; what its living actors carry;
    // who died where not every game was looking; whose game runs the NPCs around whom.
    cb.onZones = [](const ZoneStates& z) { main_thread::postKeep([z] { zones::apply(z); }); };
    cb.onPlaces = [](const PlaceStates& p) { main_thread::postKeep([p] { zones::apply(p); }); };
    cb.onNpcLoot = [](const NpcLoot& l) { main_thread::postKeep([l] { containers::applyLoot(l); }); };
    cb.onFate = [](const ActorFate& f) { main_thread::postKeep([f] { fates::apply(f); }); };
    cb.onStewards = [](const Stewards& st) {
        std::string text;
        for (const auto& w : st.who)
            text += std::format("{}player {}: player {}'s game", text.empty() ? "" : ", ", static_cast<int>(w.player),
                                static_cast<int>(w.steward));
        LOG_I(Sync, "whose game runs the NPCs around each player now: {} (player 0 is the host)", text);
    };
    // Places on another player's map: on ours too (see map_markers.h).
    cb.onMapMarkers = [&names](const MapMarkers& m) {
        std::string who;
        if (m.player != kNoPlayer) {
            const auto it = names.find(m.player);
            who = it != names.end() ? it->second : std::format("Player {}", static_cast<int>(m.player));
        }
        main_thread::postKeep([m, who] { map_markers::apply(m, who); });
    };
    // Sleeping and waiting: asked for, passed for the party, or run out (see world_sync.h).
    cb.onTimeSkip = [&names, &ownPlayer](const TimeSkip& t) {
        const auto it = names.find(t.player);
        const std::string who = it != names.end() ? it->second : std::format("Player {}", static_cast<int>(t.player));
        main_thread::postKeep([t, who, ours = t.player == ownPlayer] { world_sync::onTimeSkip(t, who, ours); });
    };
    // Guest: which co-op game the host's is, and when the host's game saves (saves.h).
    cb.onCampaign = [](const CampaignMark& m) { saves::onCampaign(m); };
    // Games that drifted apart (drift_check.h). Host: a guest told how things stand in its
    // game; ours looks at the same things on the game thread, and the session compares
    // (takeAnswers below). Guest: what the host's game has differently is put right here.
    cb.onStateCheck = [](PlayerId p, const StateCheck& c) { main_thread::post([p, c] { drift_check::look(p, c); }); };
    cb.onStateFix = [&ownPlayer](const StateFix& f) {
        main_thread::postKeep([f, we = ownPlayer] { drift_check::fix(f, we); });
    };
    // A party vote on a story choice opened, got an answer or closed (see votes.h).
    cb.onVote = [&names](const PartyVote& v) {
        const auto it = names.find(v.player);
        votes::apply(v, it != names.end() ? it->second : std::format("Player {}", static_cast<int>(v.player)));
    };
    // A quest moved on in another player's game: ours does the same (see quests.h).
    cb.onQuest = [&names](const QuestProgress& q) {
        std::string who;
        if (q.player != kNoPlayer && !q.late) {
            const auto it = names.find(q.player);
            who = it != names.end() ? it->second : std::format("Player {}", static_cast<int>(q.player));
        }
        main_thread::postKeep([q, who] { quests::apply(q, who); });
    };
    // Another player was handed a reward in a talk or by a quest: our player gets the same
    // unless our own game handed it over too (see rewards.h).
    cb.onQuestReward = [&names](const QuestReward& r) {
        const auto it = names.find(r.player);
        std::string who = it != names.end() ? it->second : std::format("Player {}", static_cast<int>(r.player));
        main_thread::postKeep([r, who] { rewards::heard(r, who); });
    };
    // Host: a guest walked into a trigger box (an ambush ...); our game runs it. Guest:
    // the host's game ran one; ours runs it too (triggers.h).
    const bool hosting = settings.mode == "host";
    cb.onTrigger = [hosting](const TriggerEnter& t) {
        main_thread::postKeep([t, hosting] {
            if (hosting) triggers::runForGuest(t.trigger, t.slot, static_cast<int>(t.player));
            else triggers::runForHost(t.trigger, t.slot, static_cast<int>(t.player));
        });
    };
    // Guest: a random encounter the host's game runs; ours runs the same one (encounters.h).
    cb.onEncounter = [](const Encounter& e) { main_thread::postKeep([e] { encounters::apply(e); }); };
    // Barrels, cars... another player's game saw burn or blow up (see destruction.h).
    cb.onDestruction = [](const Destruction& d) { main_thread::postKeep([d] { destruction::apply(d); }); };
    // A grenade or mine another player threw: where it is, how it ended (see throwables.h).
    cb.onTrade = [](const Trade& t) { main_thread::postKeep([t] { trade::apply(t); }); };
    cb.onPartyPing = [](const PartyPing& p) { main_thread::post([p] { pings::apply(p); }); };
    cb.onThrown = [](const Thrown& t) { main_thread::postKeep([t] { throwables::apply(t); }); };
    cb.onHazard = [](const HazardSpawn& h) { main_thread::postKeep([h] { hazards::apply(h); }); };
    cb.onShots = [](const std::vector<Shot>& shots, const std::vector<ShotImpact>& impacts) {
        main_thread::postKeep([shots, impacts] { shot_sync::apply(shots, impacts); });
    };
    // Something another player built, moved, scrapped or stored in a settlement (see workshop.h).
    cb.onWorkshop = [](const WorkshopChange& w) { main_thread::postKeep([w] { workshop::apply(w); }); };
    cb.onFact = [](const SettlementFact& f) { main_thread::postKeep([f] { settlements::apply(f); }); };
    // Guest: a radio line started in the host's game; ours plays the same, in step (radio.h).
    cb.onRadio = [](const RadioLine& r) { main_thread::post([r] { radio::apply(r); }); };
    // Another player's game paid kill XP: ours pays the same unless it already did (xp.h).
    cb.onKillXp = [&names](const KillXp& k) {
        const auto it = names.find(k.player);
        std::string who = it != names.end() ? it->second : std::format("Player {}", static_cast<int>(k.player));
        main_thread::post([k, who] { xp::heard(k.actor, k.xp, who); });
    };
    cb.onNpcGear = [](const NpcGear& g) { main_thread::post([g] { npcs::applyGear(g.npc, g.items); }); };
    // Guest: the host's sky and clock (see world_sync.h).
    cb.onWorld = [](const WorldState& w) { main_thread::post([w] { world_sync::apply(w); }); };
    // Dying in co-op: who is down, stimpaks, respawns (see party_life.h).
    cb.onLife = [](const PlayerLife& l) { main_thread::postKeep([l] { party_life::onLife(l); }); };
    cb.onStimpak = [](const StimpakUsed& u) { main_thread::postKeep([u] { party_life::onStimpak(u); }); };
    cb.onRespawn = [](const PartyRespawn& r) { main_thread::postKeep([r] { party_life::onRespawn(r); }); };
    cb.onWipe = [] { main_thread::postKeep([] { party_life::onWipe(); }); };
    cb.onGiveUp = [](PlayerId p) { main_thread::postKeep([p] { party_life::onGiveUp(p); }); };
    // Which area of the world each other player is in (a cellar has its own coordinates):
    // a stand-in only stands here while its player is in our area (see Puppets::sync).
    std::uint32_t areaSent = 0;
    // Our own loading screens: once one has ended (and our character's new place has reached
    // the host), a guest asks what changed while it loaded (CatchUp).
    int  loadsSeen = load_watch::loadsDone();
    Tick catchUpAt = 0;
    cb.onArea = [&areas](const PlayerArea& a) {
        LOG_I(Net, "player {} is now in area {:08X}", static_cast<int>(a.player), a.area);
        areas[a.player] = a.area;
    };
    // Guest: the actors of the host's world it is sending us (see npcs.h).
    std::unordered_set<NetId> hostNpcs;
    cb.onNpcSpawn = [&hostNpcs](const NpcSpawn& n) {
        hostNpcs.insert(n.id);
        LOG_D(Sync, "the host now sends its actor {:08X} (record {:08X}) as net id {}", n.refForm, n.baseForm, n.id);
    };
    cb.onNpcGone = [&hostNpcs](NetId id) {
        hostNpcs.erase(id);
        LOG_D(Sync, "the host stopped sending net id {}", id);
    };
    // An action of someone else's actor. Its movement is shown a little in the past, so the
    // action waits until the movement shown reaches the moment it happened (event_timing).
    struct WaitingEvent {
        AnimEvent ev;
        Tick      arrived = 0;
    };
    std::vector<WaitingEvent> waitingEvents;
    Tick eventClock = 0;  // the loop's tick, for the callback
    std::uint64_t eventsHeld = 0, eventsLate = 0;
    const auto playEventNow = [&hostNpcs](const AnimEvent& e) {
        if (hostNpcs.count(e.actor)) {
            LOG_T(Sync, "animation event '{}' for the host's actor {}", e.name, e.actor);
            main_thread::post([e] { npcs::playEvent(e.actor, e.name); });
            return;
        }
        LOG_T(Anim, "animation event '{}' for avatar {}", e.name, e.actor);
        main_thread::post([e] { Puppets::get().playEvent(e.actor, e.name); });
    };
    cb.onAnimEvent = [&waitingEvents, &eventClock, &playEventNow, this](const AnimEvent& e) {
        if (!settings.eventTiming || e.tick == 0) playEventNow(e);
        else waitingEvents.push_back({e, eventClock});
    };
    cb.onChat = [this, &names](const Chat& c) {
        const auto it = names.find(c.from);
        const std::string who = it != names.end() ? it->second : std::format("player {}", static_cast<int>(c.from));
        LOG_I(Net, "chat {}: {}", who, c.text);
        owner.addChatLine(std::format("{}: {}", who, c.text));
    };

    std::optional<HostSession> host;
    std::optional<ClientSession> guest;
    CoopStatus st;
    if (settings.mode == "host") {
        host.emplace(*net, cfg, cb);
        {
            const float units = std::clamp(settings.areaStewardRangeMeters, 30.f, 400.f) * 70.f;
            host->setStewardRules(settings.areaStewards, {units, units * 1.33f});
        }
        if (steam::netAvailable()) main_thread::post([] { steam::hostLobby(4); });  // invites need a lobby
        if (!host->start(settings.port)) {
            LOG_E(Net, "could not listen on UDP {}", settings.port);
            st.mode = CoopStatus::Mode::Disconnected;
            st.detail = std::format("Could not listen on UDP port {}. Is another game using it?", settings.port);
            owner.publishStatus(st);
            return;
        }
    } else {
        guest.emplace(*net, cfg, cb);
        if (!guest->join(settings.address)) {
            LOG_E(Net, "bad address {}", settings.address);
            st.mode = CoopStatus::Mode::Disconnected;
            st.detail = "Bad address. Use host:port, for example 203.0.113.5:27015, or accept a Steam invite.";
            owner.publishStatus(st);
            return;
        }
    }

    Puppets::get().measureDamage(host.has_value());
    using clock = std::chrono::steady_clock;
    const auto t0 = clock::now();
    const auto period = std::chrono::microseconds(1000000 / kTickRate);
    auto next = t0;
    float localHealth = 1.0f;
    bool localSneak = false;
    std::optional<Appearance> myLook;
    std::optional<Equipment> myGear;
    bool lookSent = false, gearSent = false;
    std::unordered_map<NetId, std::pair<std::uint32_t, std::shared_ptr<const Appearance>>> lookCache;
    std::unordered_map<NetId, std::pair<std::uint32_t, std::shared_ptr<const Equipment>>> gearCache;
    // Host: the actors being sent, by reference id (net id, tick last read).
    std::unordered_map<std::uint32_t, std::pair<NetId, Tick>> npcIds;
    // When the game thread last handed over a read of the host's actors. While it hands over
    // nothing (the host's game stands still: a menu that pauses, a long hitch), no actor is
    // given up: Dec 21 test, the host's game stood still for 2 to 4 s several times in the
    // Concord fight, every enemy was handed back to the guest's own game, which fought on by
    // itself and had a raider dead that still lived on the host.
    Tick npcReadAt = 0;
    Tick nextNpcRead = 0, nextObjectRead = 0;
    struct ObjectBox {
        std::mutex               mtx;
        std::vector<ObjectState> moves, rest;
        std::vector<ObjectGone>  gone;
    };
    const auto objectBox = std::make_shared<ObjectBox>();
    // The host's sky and clock, read on the game thread and sent from here.
    struct WorldBox {
        std::mutex mtx;
        WorldState state;
        bool       fresh = false;
    };
    const auto worldBox = std::make_shared<WorldBox>();
    Tick nextWorldRead = 0, nextLifeLook = 0;
    bool worldSessionTold = false;
    Tick nextCampaignLook = 0;
    std::uint64_t campaignTold = 0;
    bool ownCollectionAsked = false;
    Tick ownPapersAt = 0;       // when what we carry is told to the party; 0 = not set yet
    bool ownPapersAsked = false;
    bool npcSending = false, npcViewsPosted = false;
    Tick lastTick = 0;
    bool takeoverFailed = false;
    // A guest as the steward of its area (wp/stewards.h): the actors it asked the host to
    // announce, and when.
    bool stewardNow = false;
    std::unordered_map<std::uint32_t, Tick> stewardClaims;
    std::uint64_t stewardSnapshots = 0, stewardEvents = 0;
    std::uint64_t npcEventsSent = 0, npcSnapshotsSent = 0, npcPacketsSent = 0;
    while (!stop.stop_requested()) {
        const Tick tick = static_cast<Tick>((clock::now() - t0) / period) + 1;
        const NetId avatar = host ? host->avatar() : guest->avatar();
        ownAvatar = avatar;
        eventClock = tick;
        ownPlayer = host ? host->self() : guest->playerId();
        g_sessionHost = host ? host->self() : guest->hostId();
        lastTick = tick;
        const auto ownD = ownDifficulty.load();

        if (host) {
            if (ownD != 255) host->setDifficulty(ownD);
            host->update(tick);
        } else {
            guest->update(tick);
        }

        // The session is ours to host: the host handed it to us when it left, or it has been
        // gone too long. Our game goes from guest to host in place: the session keeps its
        // number, everyone keeps their player id, and the others find us by themselves.
        if (guest && guest->state() == ClientSession::State::TakingOver) {
            const Takeover t = guest->takeover();
            LOG_I(Net, "taking the session over as host ({}): we stay player {}, the old host's last copy of its records is "
                       "{} bytes",
                  t.goodbye ? "the host left" : "the host is gone", static_cast<int>(t.self), t.state.size());
            guest.reset();
            net.reset();  // only one Steam transport may exist at a time
            net = makeNet();
            host.emplace(*net, cfg, cb);
            host->adopt(t);
            if (!host->start(settings.port)) {
                LOG_E(Net, "could not listen on UDP {} to take the session over", settings.port);
                st = {};
                st.mode = CoopStatus::Mode::Disconnected;
                st.detail = std::format("The host left, and this game could not take the session over: UDP port {} is in use.",
                                        settings.port);
                owner.publishStatus(st);
                sayOnScreen(st.detail);
                takeoverFailed = true;
                break;
            }
            g_sessionHost = host->self();
            main_thread::postKeep([] {
                npcs::takeOver();
                if (steam::netAvailable()) {
                    // The old lobby may belong to anyone now; invites need one that is ours.
                    steam::leaveLobby();
                    steam::hostLobby(4);
                }
            });
            Puppets::get().measureDamage(true);
            hostNpcs.clear();
            npcIds.clear();
            npcRefs.clear();
            npcSending = false;
            worldSessionTold = false;
            ownCollectionAsked = false;
            lookSent = gearSent = false;
            areaSent = 0;
            sayOnScreen(t.goodbye ? "The host left. You are hosting the session now."
                                  : "The host can't be reached. You are hosting the session now.");
            continue;
        }
        // Our place in the session, noted on disk when it is new.
        if (tick % kTickRate == 0) {
            const SessionTicket ours = host ? host->ticket() : guest->ticket();
            if (ours.valid() && ours != savedTicket) {
                savedTicket = ours;
                saveTicket(ours);
            }
        }

        // Names for chat lines and party frames.
        names.clear();
        if (host) {
            for (const auto& p : host->players()) names[p.id] = p.name;
        } else {
            for (const auto& [id, n] : guest->players()) names[id] = n;
        }

        // The host's difficulty owns the session: a guest's game is switched to it, Survival
        // and its rules included (no fast travel), and back when the session ends (see
        // difficulty.h). Checked about once a second, so a change in the Settings menu
        // during the session is put back.
        if (guest && guest->state() == ClientSession::State::InSession && ownD != 255) {
            const auto hostD = guest->hostDifficulty();
            if (!difficultyWarned) {
                // Let in with other DLC than the host's: say once what that means.
                if (const auto warn = dlcWarning(guest->hostDlc(), guest->ownDlc()); !warn.empty()) {
                    LOG_W(Net, "dlc: host has {}, we have {}; shown to the player: {}", dlcList(guest->hostDlc()),
                          dlcList(guest->ownDlc()), warn);
                    sayOnScreen(warn);
                }
                difficultyWarned = true;
                LOG_I(Core, "host difficulty {} ({}), ours {} ({})", hostD, difficultyName(hostD), ownD,
                      difficultyName(ownD));
                if (hostD != ownD)
                    owner.addChatLine(std::format("* Co-op: the host plays on {}. Their difficulty applies to this "
                                                  "session.",
                                                  difficultyName(hostD)));
            }
            if (!difficultyHeld || tick >= nextDifficultyLook) {
                difficultyHeld = true;
                nextDifficultyLook = tick + kTickRate;
                main_thread::post([hostD] { difficulty::keepHosts(hostD); });
            }
        } else if (difficultyHeld) {
            difficultyHeld = false;
            difficultyWarned = false;
            main_thread::post([] { difficulty::sessionEnded(); });
        }

        if (localFresh.exchange(false)) {
            ActorState s;
            {
                std::scoped_lock lock(mtx);
                s = local;
            }
            {
                std::scoped_lock lock(mtx);
                if (pendingLook) {
                    myLook = std::move(pendingLook);
                    pendingLook.reset();
                    lookSent = false;
                }
                if (pendingGear) {
                    myGear = std::move(pendingGear);
                    pendingGear.reset();
                    gearSent = false;
                }
            }
            localHealth = s.health;
            localSneak = (s.flags & ActorFlags::kSneaking) != 0;
            if (host) host->publishMany({s});
            else guest->publishMany({s});
        }
        if (avatar != kInvalidNetId) requestLocalSample(avatar, tick);

        // Actions of the others whose moment the movement shown has reached. Never held
        // longer than a third of a second: a late action beats a missing one.
        if (!waitingEvents.empty()) {
            std::size_t kept = 0;
            for (auto& w : waitingEvents) {
                const auto shown = host ? host->playbackTick(w.ev.actor, tick) : guest->playbackTick(w.ev.actor, tick);
                const bool tooLong = tick > w.arrived + kTickRate / 3;
                if (shown && static_cast<double>(w.ev.tick) > *shown && !tooLong) {
                    if (kept != static_cast<std::size_t>(&w - waitingEvents.data())) waitingEvents[kept] = std::move(w);
                    ++kept;
                    continue;
                }
                if (tick > w.arrived) ++eventsHeld;
                if (tooLong) ++eventsLate;
                LOG_T(Anim, "action '{}' of {} played {} ticks after it arrived (its moment: tick {}, shown now: {:.1f})",
                      w.ev.name, w.ev.actor, tick - w.arrived, w.ev.tick, shown ? *shown : -1.0);
                playEventNow(w.ev);
            }
            waitingEvents.resize(kept);
        }
        if (settings.eventTiming && tick % (kTickRate * 60) == 0 && (eventsHeld || eventsLate))
            LOG_D(Anim, "action timing: {} actions held back to their moment so far, {} of them gave up waiting after a "
                        "third of a second",
                  eventsHeld, eventsLate);

        // What the host's world did to other players' stand-ins is their damage to take.
        // The same for a guest whose game runs the world around other guests (a steward).
        if (host)
            for (const auto& hit : Puppets::get().takeHits())
                host->sendHit(HitEvent{avatar, hit.avatar, 0, 0, hit.points});
        else if (stewardNow)
            for (const auto& hit : Puppets::get().takeHits())
                guest->sendHit(HitEvent{avatar, hit.avatar, 0, 0, hit.points});

        // Loose objects our own game is moving go to everyone else (see objects.h).
        const bool inSession = host ? host->connectionCount() > 0 : guest->state() == ClientSession::State::InSession;
        // The host's sky and clock go to the guests every five seconds (see world_sync.h).
        if (inSession && !worldSessionTold) {
            saves::sessionStarted(host.has_value(), settings.name);
            worldSessionTold = true;
            main_thread::post([isHost = host.has_value()] { world_sync::sessionStarted(isHost); });
        }
        // The host names its co-op game (again when a save of another one was loaded) and
        // says when its game saved: the guests' games save then too (saves.h).
        if (host && tick >= nextCampaignLook) {
            nextCampaignLook = tick + kTickRate;
            const auto campaign = saves::hostCampaign();
            const bool saved = saves::takeHostSaved();
            if (campaign != campaignTold || saved) {
                campaignTold = campaign;
                host->sendCampaign(campaign, settings.name, saved);
            }
        }
        if (host && inSession && world_sync::enabled()) {
            if (world_sync::takeSendNow()) nextWorldRead = tick;  // the sky or the clock jumped
            if (tick >= nextWorldRead) {
                nextWorldRead = tick + static_cast<Tick>(5 * kTickRate);
                main_thread::post([box = worldBox] {
                    const auto s = world_sync::sample();
                    std::scoped_lock lock(box->mtx);
                    box->state = s;
                    box->fresh = true;
                });
            }
            std::optional<WorldState> world;
            {
                std::scoped_lock lock(worldBox->mtx);
                if (worldBox->fresh) world = worldBox->state;
                worldBox->fresh = false;
            }
            if (world) host->sendWorld(*world);
        }
        // Our own area, when it changed. The host notes it also while alone, so that a
        // guest who joins later is told.
        if (const auto area = ownArea.load(std::memory_order_relaxed);
            area && area != areaSent && (host || inSession)) {
            areaSent = area;
            LOG_I(Net, "our character is now in area {:08X}; telling the others", area);
            if (host) host->setArea(area);
            else guest->setArea(area);
        }
        // Past a loading screen (a door, fast travel): the place we came to may have changed
        // while we loaded, or before we got here, in ways told once and lost on us then (Dec 21
        // test: the host looted a container while the guest was loading; it stayed full for
        // the guest). Two and a half seconds on, when our new place is known to the host, a
        // guest asks; the host tells it again how the world stands.
        if (const int loads = load_watch::loadsDone(); loads != loadsSeen) {
            loadsSeen = loads;
            catchUpAt = tick + static_cast<Tick>(kTickRate * 5 / 2);
        }
        if (catchUpAt && tick >= catchUpAt && !load_watch::loading()) {
            catchUpAt = 0;
            if (guest && inSession && guest->catchUp())
                LOG_I(Net, "past a loading screen: asked the host how the world stands now");
        }
        // Dying in co-op: our own character is watched on the game thread; what it decides
        // (we went down, a stimpak for a partner, giving up, the host's respawn place) goes
        // out from here. It keeps running while something is in progress, also when the
        // last guest just left.
        if (party_life::enabled() && ownPlayer != kNoPlayer && (inSession || party_life::busy())) {
            if (tick >= nextLifeLook) {
                nextLifeLook = tick + static_cast<Tick>(kTickRate / 20);
                std::vector<party_life::Partner> partners;
                const auto& lifeReg = host ? host->registry() : guest->registry();
                for (NetId id : host ? host->remoteAvatars() : guest->remoteAvatars()) {
                    const auto* e = lifeReg.find(id);
                    if (!e) continue;
                    party_life::Partner p{e->owner, id, {}};
                    if (auto n = names.find(e->owner); n != names.end()) p.name = n->second;
                    partners.push_back(std::move(p));
                }
                main_thread::post([we = ownPlayer, isHost = host.has_value(), partners = std::move(partners)] {
                    party_life::update(we, isHost, partners);
                });
            }
            const auto life = party_life::take();
            if (life.life) {
                if (host) host->setLife(*life.life);
                else guest->setLife(*life.life);
            }
            for (const PlayerId target : life.stimpaks) {
                if (host) host->useStimpak(target);
                else guest->useStimpak(target);
            }
            if (life.giveUp && guest) guest->giveUp();
            if (host)
                for (const auto& [player, place] : life.respawns) {
                    const PartyRespawn sent = host->respawn(player, place);
                    main_thread::post([sent] { party_life::onRespawn(sent); });
                }
        }
        // Containers: what our own character took or put in goes to the others. The host
        // also notes it while it is still alone, for whoever joins later.
        if ((host || inSession) && ownPlayer != kNoPlayer) {
            containers::setHost(host.has_value());
            for (const auto& c : containers::take()) {
                if (host) host->sendContainer(c.container, c.item, c.count);
                else guest->sendContainer(c.container, c.item, c.count);
            }
            // The host's containers are the truth for everyone; a guest says what its own
            // hold where the host's game has nothing loaded.
            for (auto& c : containers::takeContents()) {
                if (host) host->sendContents(std::move(c));
                else guest->sendContents(std::move(c));
            }
            // Magazines and bobbleheads belong to the party. The host's save counts from
            // the start: its collection is noted once, for everyone who joins.
            if (host && !ownCollectionAsked) {
                ownCollectionAsked = true;
                main_thread::post([] { collectibles::reportOwn(); });
            }
            for (const auto& f : collectibles::take()) {
                if (host) host->sendCollected(f.item, f.before, f.ref);
                else guest->sendCollected(f.item, f.ref);
            }
            // Quest stages, objectives and completions of our own game: the party's.
            for (const auto& c : quests::take()) {
                if (host) host->sendQuest(c.quest, c.what, c.value);
                else guest->sendQuest(c.quest, c.what, c.value);
            }
            // What a talk or a quest handed our own player: every player gets the same (rewards.h).
            for (const auto& r : rewards::take()) {
                if (host) host->sendQuestReward(r.item, r.count, r.quest);
                else guest->sendQuestReward(r.item, r.count, r.quest);
            }
            // Kill XP our own game paid: every player gets the same (xp.h).
            xp::setHost(host.has_value());
            party_hits::setHost(host.has_value());
            // The host's enemy scaling rules: ours apply here, and go to the guests (scaling.h).
            if (host) {
                const PartyScaling rules = scaling::hostRules();
                host->setPartyScaling(rules);
                scaling::sessionRules(rules, true);
            }
            for (const auto& k : xp::take()) {
                if (host) host->sendKillXp(k.actor, k.xp);
                else guest->sendKillXp(k.actor, k.xp);
            }
            // Bounties and faction stances our game saw change (the host's whole table at first).
            crimes::setHost(host.has_value());
            for (const auto& f : crimes::take()) {
                if (host) host->sendFactionState(f);
                else guest->sendFactionState(f);
            }
            // Our own light, chems and slowed time, when they changed (fx.h).
            if (const auto own = fx::take()) {
                if (host) host->sendPlayerFx(own->light, own->slow, own->chems);
                else guest->sendPlayerFx(own->light, own->slow, own->chems);
            }
            // Our own power armor: fusion core, pieces on the frame, jetpack (suit.h).
            if (auto own = suit::take()) {
                if (host) host->sendSuitWear(std::move(*own));
                else guest->sendSuitWear(std::move(*own));
            }
            // Holotapes and notes belong to the party. What we carry already counts too, told
            // a few seconds in: by then a guest has heard what the party has.
            if (!ownPapersAsked) {
                if (!ownPapersAt) ownPapersAt = tick + static_cast<Tick>(5 * kTickRate);
                else if (tick >= ownPapersAt) {
                    ownPapersAsked = true;
                    main_thread::post([] { papers::reportOwn(); });
                }
            }
            for (const auto& f : papers::take()) {
                if (host) host->sendPaper(f.item, f.what, f.before, f.ref);
                else guest->sendPaper(f.item, f.what, f.ref);
            }
            // How our own character is, when that changed (status.h), and what happened to it
            // or what it set off since the last tick (combat_fx.h).
            status::setHost(host.has_value());
            combat_fx::setHost(host.has_value());
            if (auto own = status::take()) {
                if (host) host->sendPlayerStatus(std::move(*own));
                else guest->sendPlayerStatus(std::move(*own));
            }
            for (auto& f : combat_fx::take()) {
                if (host) host->sendCombatFx(std::move(f));
                else guest->sendCombatFx(std::move(f));
            }
            // Limbs our game saw come off (gore.h), and our legendary enemies that mutated.
            gore::setHost(host.has_value());
            legendary::setHost(host.has_value());
            for (const auto& l : gore::take()) {
                if (host) host->sendLimbsOff(l.actor, l.limbs);
                else guest->sendLimbsOff(l.actor, l.limbs);
            }
            for (const auto& m : legendary::take())
                if (host) host->sendMutation(m.actor, m.spell);
            // Story choices our game holds back until the party has voted, and our own answers.
            votes::setSession(host.has_value(), ownPlayer, static_cast<int>(names.size()));
            {
                const auto out = votes::take();
                for (const auto& ask : out.asks) {
                    if (host) host->askVote(ask.quest, ask.stage);
                    else guest->askVote(ask.quest, ask.stage);
                }
                for (const auto& cast : out.casts) {
                    if (host) host->castVote(cast.id, cast.yes);
                    else guest->castVote(cast.id, cast.yes);
                }
            }
            // Enemy levels, area clocks and cleared places: the host's are everyone's (zones.h).
            zones::setHost(host.has_value());
            if (auto report = zones::take(); report && host) {
                const auto zonesSent = host->sendZones(report->hostLevel, report->hours, report->zones);
                const auto placesSent = host->sendPlaces(report->places);
                if (zonesSent || placesSent)
                    LOG_D(Sync, "zones (host): {} zones and {} places changed in our game and were told to the guests (our level {}, "
                                "game hour {})",
                          zonesSent, placesSent, report->hostLevel, report->hours);
            }
            // Deaths our game saw where the others were not looking (fates.h).
            fates::setHost(host.has_value());
            for (const auto& f : fates::take()) {
                if (host) host->sendFate(f.actor, f.dead, f.party);
                else if (f.dead) guest->sendFate(f.actor, true, f.party);
            }
            // What the host's living actors carry (containers.h, npc_loot).
            for (const auto& l : containers::takeLoot())
                if (host) host->sendNpcLoot(l);
            // Locks our game saw opened or locked again (before the doors: a gate is unlocked
            // before it swings open).
            for (const auto& l : locks::take()) {
                if (host) host->sendLockState(l.ref, l.locked);
                else guest->sendLockState(l.ref, l.locked);
            }
            // Our own talks and what they changed, the host's scenes, what we made at a station.
            talks::setHost(host.has_value());
            scenes::setHost(host.has_value());
            for (const auto& list : {talks::take(), scenes::take(), crafting::take()})
                for (const auto& e : list) {
                    if (host) host->sendStory(e.kind, e.a, e.b, e.value);
                    else guest->sendStory(e.kind, e.a, e.b, e.value);
                }
            // Places our own game has on its map that the party did not have.
            if (auto places = map_markers::take(); !places.empty()) {
                if (host) host->sendMapMarkers(places);
                else guest->sendMapMarkers(std::move(places));
            }
            // Our own character slept in a bed or waited: the party is asked (see world_sync.h).
            for (const float hours : world_sync::takeSkips()) {
                if (host) host->askTimeSkip(hours);
                else guest->sendTimeSkip(hours);
            }
            // Doors, fridges and lids our own character opened or closed.
            for (const auto& d : doors::take()) {
                if (host) host->sendOpenState(d.ref, d.open);
                else guest->sendOpenState(d.ref, d.open);
            }
            // Calmed creatures, companions, who can't die (allies.h).
            allies::setRole(host.has_value(), host ? host->self() : guest->playerId());
            for (auto& e : allies::take()) {
                if (host) host->sendAllyEvent(std::move(e));
                else guest->sendAllyEvent(std::move(e));
            }
            // Traps and mines, switches, turrets and what terminals switch (switches.h).
            switches::setHost(host.has_value());
            for (const auto& w : switches::take()) {
                if (host) host->sendWorldSwitch(w);
                else guest->sendWorldSwitch(w);
            }
        }
        // Games that drifted apart (drift_check.h): a guest sends what its game saw at its
        // last look; the host compares what its own game saw of a guest's things and tells
        // that guest what to put right.
        drift_check::setRole(!host && inSession, host && inSession);
        if (host) {
            for (const auto& a : drift_check::takeAnswers()) host->answerStateCheck(a.guest, a.said, a.ours);
        } else if (auto seen = drift_check::take(); !seen.empty() && inSession) {
            guest->sendStateCheck(std::move(seen));
        }
        // Trigger boxes our character walked into: the host's game runs them (triggers.h).
        // And every box the host's game runs, the guests' games run too.
        triggers::setRole(!host && inSession, host && inSession);
        if (!host) {
            for (const auto& t : triggers::take())
                if (inSession) guest->sendTrigger(t.trigger, t.slot);
        } else {
            for (const auto& r : triggers::takeRan())
                host->sendTriggerRan(r.trigger, r.slot, static_cast<PlayerId>(r.who));
        }
        // Random encounters our game runs: every guest's game runs the same ones (encounters.h).
        encounters::setRole(!host && inSession, host && inSession);
        if (host) {
            for (const auto& e : encounters::take()) host->sendEncounter(e);
        }
        // Radio lines our game started: as the host, every guest's radio plays them too.
        radio::setRole(!host && inSession, host && inSession);
        if (host && inSession)
            for (const auto& r : radio::take()) host->sendRadio(r);
        // Grenades and mines our own character threw: where each is, how it ended. Taken
        // every tick, in a session or not, so nothing from before a session is told in it.
        for (const auto& t : throwables::take()) {
            if (!inSession || ownPlayer == kNoPlayer) continue;
            if (host) host->sendThrown(t);
            else guest->sendThrown(t);
        }
        // Our own steps of a trade with another player, and our marks for the party.
        pings::setRole(inSession ? ownPlayer : kNoPlayer, host.has_value());
        for (auto& t : trade::take()) {
            if (!inSession || ownPlayer == kNoPlayer) continue;
            if (host) host->sendTrade(std::move(t));
            else guest->sendTrade(std::move(t));
        }
        for (const auto& p : pings::take()) {
            if (!inSession || ownPlayer == kNoPlayer) continue;
            if (host) host->sendPartyPing(p);
            else guest->sendPartyPing(p);
        }
        // Every projectile our own character fired and where each landed (shot_sync.h), and
        // the fire, gas or radiation our game saw appear (hazards.h). Taken every tick, like
        // the throws above.
        {
            std::vector<Shot> fired;
            shot_sync::take(inSession ? avatar : kInvalidNetId, fired);
            if (inSession && ownPlayer != kNoPlayer) {
                if (!fired.empty()) {
                    if (host) host->sendShots(fired, {});
                    else guest->sendShots(fired, {});
                    shot_sync::sent(fired);
                }
                const auto landed = shot_sync::takeImpacts(avatar);
                if (!landed.empty()) {
                    std::vector<Shot> none;
                    if (host) host->sendShots(none, landed);
                    else guest->sendShots(none, landed);
                }
            } else {
                (void)shot_sync::takeImpacts(kInvalidNetId);
            }
        }
        hazards::setHost(host.has_value());
        for (const auto& h : hazards::take()) {
            if (!inSession || ownPlayer == kNoPlayer) continue;
            if (host) host->sendHazard(h);
            else guest->sendHazard(h);
        }
        // Breakable things around our own character that burnt or blew up in our game.
        if (inSession && ownPlayer != kNoPlayer) {
            for (const auto& d : destruction::take()) {
                if (host) host->sendDestruction(d.ref, d.stage);
                else guest->sendDestruction(d.ref, d.stage);
            }
            // What our own character built, moved, scrapped or stored in a settlement (and,
            // as the host, what stood there before the session).
            for (const auto& w : workshop::take(ownPlayer, host.has_value())) {
                if (host) host->sendWorkshop(w);
                else guest->sendWorkshop(w);
            }
            // How our settlements stand (as the host: ratings, jobs, wires, switches, our
            // companions' affinity), or the wire, switch or job our own game changed.
            for (const auto& f : settlements::take(ownPlayer, host.has_value())) {
                if (host) host->sendFact(f);
                else guest->sendFact(f);
            }
        }
        if (objects::enabled() && inSession && ownPlayer != kNoPlayer) {
            if (tick >= nextObjectRead) {
                nextObjectRead = tick + static_cast<Tick>(objects::every());
                main_thread::post([box = objectBox, we = ownPlayer] {
                    auto report = objects::sample(we);
                    if (report.moves.empty() && report.rest.empty() && report.gone.empty()) return;
                    std::scoped_lock lock(box->mtx);
                    box->moves.insert(box->moves.end(), report.moves.begin(), report.moves.end());
                    box->rest.insert(box->rest.end(), report.rest.begin(), report.rest.end());
                    box->gone.insert(box->gone.end(), report.gone.begin(), report.gone.end());
                });
            }
            objects::Report report;
            {
                std::scoped_lock lock(objectBox->mtx);
                report.moves.swap(objectBox->moves);
                report.rest.swap(objectBox->rest);
                report.gone.swap(objectBox->gone);
            }
            if (!report.moves.empty()) {
                if (host) host->sendObjects(std::move(report.moves), false);
                else guest->sendObjects(std::move(report.moves), false);
            }
            if (!report.rest.empty()) {
                if (host) host->sendObjects(std::move(report.rest), true);
                else guest->sendObjects(std::move(report.rest), true);
            }
            for (const auto& g : report.gone) {
                if (host) host->sendObjectGone(g.ref, g.owner);
                else guest->sendObjectGone(g.ref, g.owner);
            }
        }

        // The host's world: its actors go out to the guests (see npcs.h).
        if (host && npcs::enabled()) {
            const bool anyone = host->connectionCount() > 0;
            if (anyone && tick >= nextNpcRead) {
                nextNpcRead = tick + static_cast<Tick>(npcs::every());
                npcSending = true;
                main_thread::post([box = npcBox, tick, avatar] {
                    auto samples = npcs::sampleHost(tick);
                    if (!samples.empty()) aggro::update(avatar, samples);  // who each enemy in the fight goes for
                    std::scoped_lock lock(box->mtx);
                    box->samples = std::move(samples);
                    box->fresh = true;
                });
            }
            std::vector<npcs::Sample> samples;
            bool npcRead = false;
            {
                std::scoped_lock lock(npcBox->mtx);
                if (npcBox->fresh) {
                    npcBox->fresh = false;
                    samples = std::move(npcBox->samples);
                    npcBox->samples.clear();
                    npcRead = true;
                }
            }
            if (npcRead) {
                // The time the game stood still does not count against an actor.
                if (npcReadAt && tick > npcReadAt + kTickRate / 2) {
                    const Tick stood = tick - npcReadAt;
                    for (auto& [ref, sentAs] : npcIds) sentAs.second += stood;
                    if (!npcIds.empty())
                        LOG_I(Sync, "npcs (host): our game stood still for {:.1f} s (a menu that pauses, or a hitch); the {} "
                                    "actors being sent stay ours, guests hold their copies",
                              static_cast<double>(stood) / kTickRate, npcIds.size());
                }
                npcReadAt = tick;
            }
            std::vector<ActorState> npcStates;
            npcStates.reserve(samples.size());
            for (auto& smp : samples) {
                const NetId id = host->trackNpc(smp.refForm, smp.baseForm);
                npcIds[smp.refForm] = {id, tick};
                npcRefs[id] = smp.refForm;
                smp.state.id = id;
                if (smp.gear) host->sendNpcGear(NpcGear{id, std::move(*smp.gear)});
                npcStates.push_back(smp.state);
                ++npcSnapshotsSent;
            }
            if (!npcStates.empty()) npcPacketsSent += host->publishMany(npcStates);
            for (auto it = npcIds.begin(); it != npcIds.end();) {
                if (npcReadAt > it->second.second + 2 * kTickRate) {
                    host->untrackNpc(it->second.first);
                    npcRefs.erase(it->second.first);
                    it = npcIds.erase(it);
                } else {
                    ++it;
                }
            }
            // What the host's game told those actors' animation since the last tick.
            for (const auto& [ref, name] : anim_drive::takeTapped()) {
                const auto it = npcIds.find(ref);
                if (it == npcIds.end()) continue;
                if (host->sendAnimEvent(it->second.first, name)) ++npcEventsSent;
                LOG_T(Sync, "the host's actor {:08X}: '{}' sent to guests", ref, name);
            }
            if (!anyone && npcSending) {
                npcSending = false;
                main_thread::post([] {
                    npcs::stopHost();
                    aggro::clear();
                });
            }
            if (npcSending && tick % (kTickRate * 60) == 0)
                LOG_D(Sync, "npcs (host): {} actors being sent, {} snapshots in {} packets and {} animation events so far",
                      npcIds.size(), npcSnapshotsSent, npcPacketsSent, npcEventsSent);
        }
        // A guest: its copies of those actors follow the host's.
        if (guest && npcs::enabled() && guest->state() == ClientSession::State::InSession) {
            // Are we the steward of our area: the host's game has nothing loaded here, other
            // guests stand with us, and ours is the lowest player number among them? Then our
            // game's actors go out as the host's do, and the others here follow them. Alone,
            // our own game simply runs its own world, as it always did.
            const PlayerId me = guest->playerId();
            bool steward = false;
            if (settings.areaStewards) {
                const auto& who = guest->stewards();
                if (!who.empty() && stewards::stewardOf(who, me) == me)
                    for (const auto& w : who) steward = steward || (w.player != me && w.steward == me);
            }
            if (steward != stewardNow) {
                stewardNow = steward;
                npcs::setSteward(steward);
                Puppets::get().measureDamage(steward);
                LOG_I(Sync, "npcs (guest): we are {} the steward of our area{}", steward ? "now" : "no longer",
                      steward ? "; our game's actors are told to the players around us"
                              : std::format("; the {} actors we ran are given up", npcIds.size()));
                if (!steward) {
                    for (const auto& [ref, sentAs] : npcIds) guest->releaseNpc(sentAs.first);
                    npcIds.clear();
                    npcRefs.clear();
                    stewardClaims.clear();
                    anim_drive::takeTapped();
                }
            }
            if (stewardNow) {
                if (tick >= nextNpcRead) {
                    nextNpcRead = tick + static_cast<Tick>(npcs::every());
                    main_thread::post([box = npcBox, tick] {
                        auto samples = npcs::sampleHost(tick);
                        std::scoped_lock lock(box->mtx);
                        box->samples = std::move(samples);
                        box->fresh = true;
                    });
                }
                std::vector<npcs::Sample> samples;
                bool npcRead = false;
                {
                    std::scoped_lock lock(npcBox->mtx);
                    if (npcBox->fresh) {
                        npcBox->fresh = false;
                        samples = std::move(npcBox->samples);
                        npcBox->samples.clear();
                        npcRead = true;
                    }
                }
                if (npcRead) {
                    // The time our game stood still does not count against an actor.
                    if (npcReadAt && tick > npcReadAt + kTickRate / 2)
                        for (auto& [ref, sentAs] : npcIds) sentAs.second += tick - npcReadAt;
                    npcReadAt = tick;
                }
                std::vector<ActorState> npcStates;
                npcStates.reserve(samples.size());
                for (auto& smp : samples) {
                    const auto known = guest->registry().findByForm(smp.refForm);
                    if (!known) {
                        // Nobody has announced it: we ask the host for a net id, and again
                        // every two seconds until it answers.
                        auto& asked = stewardClaims[smp.refForm];
                        if (!asked || tick > asked + 2 * kTickRate) {
                            asked = tick;
                            guest->claimNpc(smp.refForm, smp.baseForm);
                        }
                        continue;
                    }
                    if (!guest->registry().isOwner(*known, me)) continue;  // another game runs it
                    stewardClaims.erase(smp.refForm);
                    npcIds[smp.refForm] = {*known, tick};
                    npcRefs[*known] = smp.refForm;
                    smp.state.id = *known;
                    if (smp.gear) guest->sendNpcGear(NpcGear{*known, std::move(*smp.gear)});
                    npcStates.push_back(smp.state);
                    ++stewardSnapshots;
                }
                if (!npcStates.empty()) guest->publishMany(npcStates);
                for (auto it = npcIds.begin(); it != npcIds.end();) {
                    if (npcReadAt > it->second.second + 2 * kTickRate) {
                        guest->releaseNpc(it->second.first);
                        npcRefs.erase(it->second.first);
                        it = npcIds.erase(it);
                    } else {
                        ++it;
                    }
                }
                if (stewardClaims.size() > 2000) stewardClaims.clear();
                // What our game told those actors' animation since the last tick.
                for (const auto& [ref, name] : anim_drive::takeTapped()) {
                    const auto it = npcIds.find(ref);
                    if (it == npcIds.end()) continue;
                    if (guest->sendAnimEvent(it->second.first, name)) ++stewardEvents;
                }
                if (tick % (kTickRate * 60) == 0)
                    LOG_D(Sync, "npcs (guest, steward): {} of our actors told to the players around us, {} snapshots and {} "
                                "animation events so far",
                          npcIds.size(), stewardSnapshots, stewardEvents);
            }
            std::vector<npcs::View> views;
            for (const auto& e : guest->registry().list(EntityKind::Npc)) {
                // The actors another game runs: the host's, or (where the host's game has
                // nothing loaded) those of the steward of our area.
                if (!e.formId || e.owner == me) continue;
                auto s = guest->sampleRemoteNow(e.id, tick);
                if (!s) continue;
                s->id = e.id;
                npcs::View view{e.id, e.formId, e.baseForm, *s};
                if (const auto newest = guest->newestRemote(e.id)) {
                    view.haveNewest = true;
                    view.newestFlags = newest->flags;
                    view.newestHealth = newest->health;
                }
                views.push_back(std::move(view));
            }
            const bool any = !views.empty();
            if (any || npcViewsPosted || tick % kTickRate == 0)
                main_thread::post([views = std::move(views)] { npcs::apply(views); });
            npcViewsPosted = any;
            // What we did to those actors goes to the host, which owns their health.
            for (const auto& hit : npcs::takeHits())
                if (avatar != kInvalidNetId) guest->sendHit(HitEvent{avatar, hit.target, 0, 0, hit.fraction});
        }

        // Our look and gear go out once we're in, and again whenever they change.
        const bool canPublish = host || guest->state() == ClientSession::State::InSession;
        if (canPublish && myLook && !lookSent) {
            if (host) host->publishAppearance(*myLook);
            else guest->publishAppearance(*myLook);
            lookSent = true;
        }
        if (canPublish && myGear && !gearSent) {
            if (host) host->publishEquipment(*myGear);
            else guest->publishEquipment(*myGear);
            gearSent = true;
        }

        // One-off animations our player started since the last tick.
        if (settings.animSync && settings.animEvents) {
            for (const auto& name : anim_events::take()) {
                if (avatar == kInvalidNetId) break;
                if (host) host->sendAnimEvent(avatar, name);
                else guest->sendAnimEvent(avatar, name);
            }
        }

        for (const auto& text : owner.takeOutgoingChat()) {
            if (host) host->sendChat(text);
            else guest->sendChat(text);
            owner.addChatLine(std::format("{}: {}", settings.name, text));
        }

        // Draw other players a little in the past (the delay adapts to each sender's jitter)
        // so there are always two snapshots to blend.
        std::vector<RemoteView> remotes;
        std::unordered_map<PlayerId, ActorState> byOwner;
        const auto& reg = host ? host->registry() : guest->registry();
        for (NetId id : host ? host->remoteAvatars() : guest->remoteAvatars()) {
            auto s = host ? host->sampleRemoteNow(id, tick) : guest->sampleRemoteNow(id, tick);
            if (!s) continue;
            s->id = id;
            std::string name;
            PlayerId ownerId = kNoPlayer;
            if (const auto* e = reg.find(id)) {
                if (auto n = names.find(e->owner); n != names.end()) name = n->second;
                byOwner[e->owner] = *s;
                ownerId = e->owner;
            }
            RemoteView view{*s, std::move(name), ownerId, nullptr, nullptr};
            if (const auto a = areas.find(ownerId); a != areas.end()) view.area = a->second;
            if (const auto* a = host ? host->appearanceOf(id) : guest->appearanceOf(id)) {
                auto& c = lookCache[id];
                if (!c.second || c.first != a->revision) c = {a->revision, std::make_shared<const Appearance>(*a)};
                view.look = c.second;
            }
            if (const auto* e = host ? host->equipmentOf(id) : guest->equipmentOf(id)) {
                auto& c = gearCache[id];
                if (!c.second || c.first != e->revision) c = {e->revision, std::make_shared<const Equipment>(*e)};
                view.gear = c.second;
            }
            remotes.push_back(std::move(view));
        }
        main_thread::post([remotes = std::move(remotes)] { Puppets::get().sync(remotes); });

        // Diagnostics: what the Debug tab shows, and a stats line in the log every minute.
        if (tick % (kTickRate / 2) == 0) {
            diag::NetView v;
            v.role = host ? "host" : "guest";
            v.tick = tick;
            if (host) {
                v.state = "hosting";
                v.links = host->linkStats();
                for (const auto& p : host->players()) v.players.push_back(std::format("{} {}", static_cast<int>(p.id), p.name));
            } else {
                switch (guest->state()) {
                    case ClientSession::State::InSession: v.state = "in session"; break;
                    case ClientSession::State::Connecting: v.state = "connecting"; break;
                    case ClientSession::State::Rejected: v.state = "rejected: " + rejectText; break;
                    case ClientSession::State::Disconnected: v.state = "disconnected"; break;
                    case ClientSession::State::Reconnecting: v.state = "connection lost; getting back in"; break;
                    default: v.state = "idle"; break;
                }
                if (guest->state() == ClientSession::State::InSession) v.links.push_back(guest->linkStats());
                for (const auto& [id, n] : guest->players()) v.players.push_back(std::format("{} {}", static_cast<int>(id), n));
            }
            for (const auto& l : v.links)
                if (tick % (kTickRate * 60) == 0)
                    LOG_I(Net, "stats: player {} rtt {:.0f} ms (avg {:.0f}, min {:.0f}, max {:.0f}, jitter {:.0f}), "
                               "loss {:.0f}%, {} / {} packets, {} / {} KB in/out",
                          static_cast<int>(l.player), l.rttMs, l.rttAvgMs, l.rttMinMs, l.rttMaxMs, l.jitterMs,
                          l.lossPercent, l.packetsIn, l.packetsOut, l.bytesIn / 1024, l.bytesOut / 1024);
            for (const auto& l : v.links)
                if (l.lossPercent >= 20 && tick % (kTickRate * 10) == 0)
                    LOG_W(Net, "player {} link is losing {:.0f}% of packets (rtt {:.0f} ms)",
                          static_cast<int>(l.player), l.lossPercent, l.rttMs);
            diag::publishNet(std::move(v));
        }

        // Status for the Co-op window and party frames.
        st = {};
        st.ownDifficulty = ownD;
        if (host) {
            st.mode = CoopStatus::Mode::Hosting;
            st.hostDifficulty = ownD;
        } else {
            switch (guest->state()) {
                case ClientSession::State::InSession: st.mode = CoopStatus::Mode::InSession; break;
                case ClientSession::State::Rejected: st.mode = CoopStatus::Mode::Rejected; break;
                case ClientSession::State::Disconnected: st.mode = CoopStatus::Mode::Disconnected; break;
                case ClientSession::State::Reconnecting: st.mode = CoopStatus::Mode::Reconnecting; break;
                default: st.mode = CoopStatus::Mode::Connecting; break;
            }
            if (st.mode == CoopStatus::Mode::InSession) st.hostDifficulty = guest->hostDifficulty();
        }
        // No answer at all, or the connection closed before one came.
        if (guest && rejectText.empty() && !guest->failure().empty()) {
            rejectText = guest->welcomes() > 0
                             ? std::format("The session is over for you: {}.", guest->failure())
                             : std::format("Could not join: {}. Check that your friend is hosting and that you both have "
                                           "the same version of the mod.",
                                           guest->failure());
            LOG_W(Net, "joining failed: {}; shown to the player as: {}", guest->failure(), rejectText);
            sayOnScreen(rejectText);
        }
        st.detail = rejectText;
        const PlayerId me = host ? host->self() : guest->playerId();
        const PlayerId hostIs = sessionHost();
        if (st.mode == CoopStatus::Mode::Hosting || st.mode == CoopStatus::Mode::InSession) {
            st.party.push_back({me, settings.name, localHealth, me == hostIs, true, localSneak});
            st.party.back().down = party_life::isDown();
            for (const auto& [id, n] : names) {
                if (id == me) continue;
                PartyMember m{id, n, 1.0f, id == hostIs, false, false};
                m.down = party_life::isDown(id);
                if (const auto a = areas.find(id); a != areas.end()) {
                    m.elsewhere = a->second != 0 && areaSent != 0 && a->second != areaSent;
                    if (m.elsewhere) m.where = dlc::areaLabel(a->second);
                }
                if (auto it = byOwner.find(id); it != byOwner.end()) {
                    m.health = it->second.health;
                    m.sneaking = (it->second.flags & ActorFlags::kSneaking) != 0;
                }
                st.party.push_back(std::move(m));
            }
            std::sort(st.party.begin() + 1, st.party.end(),
                      [](const PartyMember& a, const PartyMember& b) { return a.id < b.id; });
        }
        owner.publishStatus(st);

        next += period;
        std::this_thread::sleep_until(next);
    }
    if (guest) guest->leave();
    saves::sessionEnded();
    // We are the host and we are leaving: the guest who has been in the session longest
    // hosts it from here on. A moment for the goodbye and our records to get out.
    if (host && !takeoverFailed && settings.hostHandover && host->connectionCount() > 0) {
        const PlayerId heir = host->handOver();
        if (heir == kNoPlayer) LOG_I(Net, "leaving: nobody can take the session over, it ends");
        else LOG_I(Net, "leaving: the session was handed to player {}", static_cast<int>(heir));
        for (int i = 0; i < 40; ++i) {
            host->update(++lastTick);
            std::this_thread::sleep_for(std::chrono::milliseconds(15));
        }
    }
    g_sessionHost = kHostPlayer;
    diag::publishNet({});
    Puppets::get().measureDamage(false);
    main_thread::post([] {
        Puppets::get().clear();
        npcs::stopHost();
        npcs::clear();
        aggro::clear();
        objects::clear();
        containers::clear();
        collectibles::clear();
        quests::clear();
        rewards::clear();
        doors::clear();
        locks::clear();
        crimes::clear();
        talks::clear();
        scenes::clear();
        crafting::clear();
        switches::clear();
        fx::clear();
        suit::clear();
        papers::clear();
        status::clear();
        combat_fx::clear();
        gore::clear();
        legendary::clear();
        allies::clear();
        zones::clear();
        fates::clear();
        map_markers::clear();
        drift_check::clear();
        votes::clear();
        xp::clear();
        triggers::clear();
        encounters::clear();
        destruction::clear();
        throwables::clear();
        trade::clear();
        pings::clear();
        hazards::clear();
        shot_sync::clear();
        workshop::clear();
        settlements::clear();
        radio::clear();
        world_sync::sessionEnded();
        difficulty::sessionEnded();
        scaling::sessionEnded();
        party_life::sessionEnded();
    });
}

}  // namespace wp::plugin
