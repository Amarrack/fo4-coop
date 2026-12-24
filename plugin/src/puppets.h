#pragma once
// Stand-in characters for other players. Game thread only: call these from
// main_thread::post, never from the network thread.
#include <atomic>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <chrono>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "settings.h"
#include "wp/messages.h"
#include "wp/types.h"

namespace wp::plugin {

struct RemoteView {
    ActorState  state;
    std::string name;   // shown on the crosshair instead of the base NPC's name
    PlayerId    owner = kNoPlayer;  // picks this player's stand-in record in WastelandParty.esl
    std::shared_ptr<const Appearance> look;   // null until the player's look arrives
    std::shared_ptr<const Equipment>  gear;   // null until their gear arrives
    // The area of the world its player is in (interior cell id, or worldspace id outdoors;
    // 0 = not known). A stand-in only exists while that is our own area too.
    std::uint32_t area = 0;
};

// The area of the world a reference is in, as PlayerArea has it; 0 = not known (no cell).
std::uint32_t areaOf(const RE::TESObjectREFR* ref);

enum class MoveMode : int {
    Path = 0,      // walks after a marker (crashed in testing before its 3D loaded; guarded now)
    Teleport = 1,  // placed exactly every frame (precise, but it slides)
    Follow = 2,    // the game keeps it at an offset from our character, walking or running there
};

class Puppets {
public:
    static Puppets& get();

    // INI: puppet_base, anim_sync, anim_floats, anim_bools, puppet_ai, move_mode ...
    void configure(const Settings& s);
    // Switchable from the Co-op window while testing; any thread.
    void setMoveMode(MoveMode m) { moveMode_ = m == MoveMode::Path ? MoveMode::Path : MoveMode::Teleport; }
    MoveMode moveMode() const { return moveMode_; }

    // Spawns missing stand-ins, moves existing ones, removes those of players who left.
    void sync(const std::vector<RemoteView>& remotes);
    // Game thread, every rendered frame: exact placement between network samples.
    void frame();
    void sweepStrays();
    // After a save has loaded: our own character's animation set is reset a few seconds
    // in (INI fix_slow_run), instead of waiting until the slow run shows.
    void resetPlayerAnimSoon();
    // Our own character's head on our own screen (INI own_head_fix). Logs the shapes its
    // head is built from and rebuilds its 3D when they aren't its own face, or always
    // when asked (the end of the intro skip). Game thread. True = a rebuild was queued.
    bool checkOwnHead(const char* why, bool always);
    // The same check a few seconds after a save has loaded. Any thread.
    void checkOwnHeadSoon();
    // Game thread: a one-off animation event of this avatar's player (jump, attack ...).
    void playEvent(NetId avatar, const std::string& name);
    void clear();
    // Damage to other players, worked out on the host (INI standin_vulnerable). While
    // `on`, a stand-in can be hit by the host's world: it gets a huge health pool so no
    // hit is cut short, whatever it loses is queued as a hit on its player (in health
    // points) and given back at once. Guests leave their stand-ins untouchable.
    struct PlayerHit {
        NetId avatar = kInvalidNetId;
        float points = 0.f;
    };
    void measureDamage(bool on) { measureDamage_ = on; }   // any thread
    // Game thread: the other players as our game has them (body, last reported state).
    struct StandIn {
        NetId      avatar = kInvalidNetId;
        RE::Actor* actor = nullptr;
        ActorState state;
        PlayerId   owner = kNoPlayer;
    };
    std::vector<StandIn> standIns();
    // Game thread: every stand-in whose body is in the world, with its player (nameplates).
    std::vector<std::pair<PlayerId, RE::Actor*>> bodies();
    // Game thread: this player's stand-in is left to the game's physics for so many seconds
    // (it was knocked off its feet: combat_fx.h); it is not placed or animated meanwhile.
    // 0 ends it at once.
    void letFall(PlayerId owner, float seconds);
    std::vector<PlayerHit> takeHits();                      // any thread
    // One line per stand-in for the F6 Debug tab; refreshed twice a second, safe from any thread.
    std::vector<std::string> debugLines() const;

    // Papyrus callbacks, re-posted to the game thread.
    void onSpawned(NetId id, std::uint32_t generation, RE::TESObjectREFR* ref);
    void onJobDone(NetId id, std::uint32_t generation);
    void onPathDone(NetId id, std::uint32_t generation);

private:
    struct Job {
        std::string what;  // for the log, e.g. "EquipItem 0001EED7"
        std::function<bool(RE::Actor*, RE::BSTSmartPointer<RE::BSScript::IStackCallbackFunctor>)> run;
    };

    struct Puppet {
        RE::ObjectRefHandle handle;
        RE::ObjectRefHandle marker;      // where Path mode walks to
        bool markerFailed = false;
        int  aliveTicks = 0;
        int  markerTicks = 0;
        int  followTicks = 1000;
        bool following = false;
        // Papyrus refused PathToReference: place the stand-in exactly instead, so it
        // still keeps up with its player (it slides rather than walks). Retried every 5 s.
        bool followRefused = false;
        int  followRetry = 0;
        bool aiOff = false;      // we turned its AI off for sliding
        int  animMoving = -1;    // last move event sent: -1 none, 0 stop, 1 start
        int  eventLogs = 0;
        int  stillTicks = 0;
        bool loggedMove = false;
        RE::NiPoint3 markerPos{};
        bool checked3D = false;
        bool headRebuilt = false;        // its 3D was rebuilt once for a wrong head
        RE::TESNPC*   base = nullptr;    // this stand-in's own base NPC
        std::uint32_t generation = 0;    // bumps on every respawn; stale callbacks are ignored
        bool pending = false;
        int  cooldown = 0;               // ticks to wait before retrying a failed spawn
        int  attempts = 0;               // give up after a few, so a bug can't fill the world
        std::string name;
        PlayerId    owner = kNoPlayer;       // its player, for the nameplate
        std::string appliedName;
        std::uint32_t lookRevision = 0;  // look the base was built with
        std::uint32_t gearRevision = 0;  // gear last applied
        std::vector<EquippedItem> wornItems;
        std::deque<Job> jobs;            // Papyrus calls that must run in order
        bool jobRunning = false;
        bool pathRunning = false;
        int  pathTicks = 0;
        int  sneakCooldown = 0;
        int  sneakWant = -1;             // last sneak state its player reported
        int  sneakTries = 0;             // tries since then
        int  sneakHold = 0;              // ticks to leave sneak alone after its player's own sneak event
        bool strippedOutfit = false;     // its own starting clothes taken off
        int  stateTicks = 0;             // for the 5-second state log line
        int  animWrites = 0;             // graph floats written since the last state log
        int  weaponCooldown = 0;
        int  weaponWant = -1;            // last wanted drawn state (-1 = none yet)
        int  weaponTries = 0;            // draw/put-away tries since it changed
        bool weaponChecked = true;       // result of the last try logged
        int  weaponHold = 0;             // ticks to leave the weapon alone after its player's own draw event
        int  weaponEventWant = -1;       // what that event asked for: 1 drawn, 0 away (the guard follows it during the hold)
        int  sprintOn = -1;              // sprint state last given to the game for it (-1 = none yet)
        int  sprintHold = 0;             // ticks to leave sprint alone after its player's own sprint event
        int  gait = -1;                  // gait its animation was last told: 0 standing, 1 walk, 2 jog, 3 run, 4 sprint
        int  gaitWant = -1;              // gait its player reports, and for how many ticks
        int  gaitTicks = 0;
        int  sneakSeen = -1;             // the stand-in's own sneak state last tick
        int  moveKick = 0;               // ticks until the move start is given again (after a sneak change)
        int  gaitLogs = 0;
        int  gaitRetry = 0;              // gait events not taken: tries so far for this gait
        int  gaitRetryWait = 0;          // ticks until the next try
        int  drawnSeen = -1;             // the stand-in's own drawn state last tick
        int  gaitResendIn = 0;           // ticks until the gait is given again (after a draw or put-away)
        bool redrawWeapon = false;       // a weapon went on while drawn: put away and drawn again once the gear is on
        int  readyTicks = 0;             // ticks since the body (3D) loaded; gear waits for it
        int  jobGap = 0;                 // ticks to wait before the next Papyrus call
        Vec3 lastTarget{};       // last position its player reported (for jump logging)
        bool  haveTarget = false;
        ActorState frameTarget{};   // exact mode: last sample, carried forward each frame
        std::chrono::steady_clock::time_point frameTargetAt{};
        bool  haveFrameTarget = false;
        RE::Actor* driven = nullptr;  // handed to anim_drive; released even if the actor is gone
        int   eventsPlayed = 0, eventsRefused = 0;
        int   driftTicks = 0;           // ticks spent too far from its player
        float driftMax = 0.f;             // worst distance in this drift, meters
        int   sentAge = 0;                // ticks since the last follow log line
        bool  vulnerableSet = false;      // made hittable, with the big health pool
        int   hitLogs = 0;
        float damageTaken = 0.f;          // health points its player was sent so far
        bool  away = false;               // its player is in another area: no stand-in until that changes
        int   wrongAreaTicks = 0;         // ticks the stand-in itself has been in another area than we are
        int   lostTicks = 0;              // ticks the stand-in has been in no cell at all, or in one that is not loaded
        bool  far = false;                // its player is outdoors too far from us to be loaded here: no stand-in until back in reach
        int   nearTicks = 0;              // ticks its player has been back in reach
        int   tiltLogs = 0;
        int   combatStops = 0;            // times its own AI started a fight and we called it off
        int   hostileTicks = 0;
        // Furniture (furniture.h): our copy of what its player is using (0 = none), the one
        // the stand-in was put into, and the bookkeeping for putting it in.
        std::uint32_t seatUse = 0;
        std::uint32_t seatRef = 0;
        std::uint32_t seatGaveUp = 0;     // put in three times without it taking: left standing there
        std::uint32_t seatMissing = 0;    // their furniture we have no copy of (logged once)
        int   seatWait = 0;               // ticks before the next step
        int   seatTries = 0;
        bool  seatCheck = false;          // look whether it took once the wait is over
        // Power armor (furniture.h): our copy of the frame its player is in or getting into
        // (0 = none), that frame's id on its player's PC, the frame the stand-in was told to
        // get into, and the bookkeeping for getting it in and out.
        std::uint32_t suitUse = 0;
        std::uint32_t suitTheirs = 0;
        std::uint32_t suitRef = 0;
        std::uint32_t suitGaveUp = 0;     // it would not stay in: left out, the frame stays blocked
        std::uint32_t suitMissing = 0;    // their frame we have no copy of (logged once)
        int   suitStage = 0;              // 0 out, 1 climbing in, 2 put in at once, 3 in, 4 getting out
        int   suitWait = 0;               // ticks before the next look
        int   suitTries = 0;              // tries to get it in for this frame
        int   suitLook = 0;               // ticks since the last "still in?" look
        int   suitClimb = 0;              // seconds its climb in (stage 1) has been watched
        std::uint32_t suitHidden = 0;     // our frame switched off: its player wears the suit, the stand-in is not in
        int   suitRefits = 0;             // times its own AI took it out and it was put back
        // One-off events of its player the stand-in refused and that are tried again
        // (a reload, a jump, a landing): its animation was busy with something else.
        struct Retry {
            std::string name;
            int         triesLeft = 0;
            int         wait = 0;         // ticks until the next try
        };
        std::vector<Retry> retries;
        int   airWant = -1;               // its player's last jump event: 1 took off or falls, 0 landed, -1 none lately
        int   airSince = 0;               // ticks since that event
        int   airOff = 0;                 // ticks its own animation has disagreed
        int   airFixes = 0;               // corrections sent for this jump
        std::chrono::steady_clock::time_point fallUntil{};  // knocked off its feet: left to the game's physics until then
    };

    void spawn(NetId id, const RemoteView& view);
    void prepare(RE::Actor* actor, Puppet& p);
    void remove(Puppet& p);
    void move(RE::Actor* actor, Puppet& p, const ActorState& s);
    void trackDrift(RE::Actor* actor, Puppet& p, const ActorState& s);
    void animate(RE::Actor* actor, Puppet& p, const ActorState& s);
    void trackDamage(RE::Actor* actor, Puppet& p, NetId id);
    bool seat(RE::Actor* actor, Puppet& p, const ActorState& s);
    bool suit(RE::Actor* actor, Puppet& p, const ActorState& s);
    void keepPeace(RE::Actor* actor, Puppet& p, NetId id);
    void applyGait(RE::Actor* actor, Puppet& p, NetId id, int gait);
    void setSprint(RE::Actor* actor, Puppet& p, NetId id, bool on, const char* why);
    void applyGear(Puppet& p, RE::Actor* actor, const Equipment& gear);
    void pumpJobs(NetId id, Puppet& p);
    void retryEvents(RE::Actor* actor, Puppet& p, NetId id);
    void watchJump(RE::Actor* actor, Puppet& p, NetId id);

    std::uint32_t baseForm_ = 0x00020593;  // generic settler: the template for stand-ins
    std::unordered_map<NetId, Puppet> puppets_;
    std::atomic<MoveMode> moveMode_ = MoveMode::Teleport;
    bool animSync_ = true;
    bool puppetAi_ = true;
    bool slideAiOff_ = true;
    RE::BSFixedString animMoveStart_, animMoveStop_;
    bool weaponDrawNative_ = true;
    std::vector<std::string> eventRetry_;  // INI anim_event_retry, lower case
    bool jumpWatch_ = true;                // INI jump_watch
    bool actionReplay_ = true;           // INI action_replay: sprint, draw, attack ... as game actions
    std::vector<RE::BSFixedString> gaitVars_;        // INI gait_vars
    int gaitValues_[4] = {0, 1, 1, 1};               // INI gait_values: walk, jog, run, sprint
    RE::BSFixedString gaitMovingVar_;                // INI gait_moving_var
    std::vector<RE::BSFixedString> gaitWalkEvents_, gaitJogEvents_, gaitRunEvents_;  // INI gait_*_events
    bool customBase_ = true;
    bool standinPlugin_ = false;
    bool warnedNoPlugin_ = false;
    bool nativeSpawn_ = false;
    bool templateFromPlayer_ = true;
    std::vector<std::string> lookParts_;
    bool syncLooks_ = true;
    bool syncGear_ = true;
    bool syncMods_ = false;
    // Left-over stand-ins (see sweepStrays).
    struct Stray {
        std::chrono::steady_clock::time_point firstSeen{}, lastSeen{}, nextTry{};
        int tries = 0;
    };
    bool standinCleanup_ = true;
    bool standinVulnerable_ = true;
    bool standinTeammate_ = true;
    bool standinSilent_ = true;
    bool friendlyFire_ = false;
    std::chrono::steady_clock::time_point ownAttackAt_{};  // host: when our own character last attacked
    std::atomic<bool> measureDamage_{false};
    std::mutex hitMtx_;
    std::vector<PlayerHit> hits_;  // under hitMtx_
    bool fixSlowRun_ = true;
    std::atomic<bool> playerResetAsked_{false};  // set from the thread that loads the save
    bool playerResetDue_ = false;
    std::chrono::steady_clock::time_point playerResetAt_{};
    std::chrono::steady_clock::time_point lastSweep_{};
    std::unordered_map<std::uint32_t, Stray> strays_;
    int strayRemovals_ = 0;
    bool syncWeapons_ = false;
    std::vector<std::uint32_t> gearSkip_;
    int gearLimit_ = 0;
    mutable std::mutex debugMtx_;
    std::vector<std::string> debugLines_;
    int debugTicks_ = 0;
    int stateEvery_ = 5;
    float driftWarnMeters_ = 4.f;
    bool gearHead_ = false;
    bool gearHidden_ = false;
    bool nativeGear_ = false;
    bool standinTraits_ = false;
    bool runtimeHead_ = true;
    bool headCheck_ = true;
    int ownHeadFix_ = 2;
    std::atomic<bool> ownHeadAsked_{false};  // set from the thread that loads the save
    std::chrono::steady_clock::time_point ownHeadCheckAt_{};    // after a load: when to look (0 = not due)
    std::chrono::steady_clock::time_point ownHeadRecheckAt_{};  // after a rebuild: when to describe it again
    int ownHeadRechecks_ = 0;  // looks still to take after a rebuild
    int ownHeadRebuilds_ = 0;  // this run of the game; a head that stays wrong is not rebuilt forever
    std::vector<RE::BSFixedString> animFloats_;
    std::vector<RE::BSFixedString> animBools_;
};

// Game thread. Puts an actor's animation set back to the neutral one (the script call
// ChangeAnimArchetype(None)). For a player character whose intro was skipped: the
// pre-war casual walk otherwise stays on whenever the weapon is put away.
bool resetAnimArchetype(RE::Actor* actor);

// Game thread. The Papyrus VM sends a method call to the script object bound to a form,
// and refuses the call when the form has none (the game binds one only to forms that
// carry scripts). Makes sure `form` has one of the VM type `typeId` (RE::BSScript::k...).
bool ensureScriptObject(const RE::TESForm* form, std::uint32_t typeId);

// Game thread. Kills an actor through the game's own script call (Actor.Kill, with no
// killer). False when the call could not be sent; an essential actor only goes down.
bool scriptKill(RE::Actor* actor, RE::Actor* killer = nullptr);  // killer: who gets the credit and XP
// Game thread. Brings a dead actor back to life (Actor.Resurrect). False when the call could
// not be sent.
bool scriptResurrect(RE::Actor* actor);

// Dying in co-op (party_life.h). Actor.SetNoBleedoutRecovery(on): an essential actor that
// ran out of health stays down (on) or gets up once it has health again (off).
// Actor.ResetHealthAndLimbs(): full health, no crippled limbs.
bool scriptNoBleedoutRecovery(RE::Actor* actor, bool on);
bool scriptResetHealthAndLimbs(RE::Actor* actor);
// ObjectReference.MoveTo: puts `ref` at `target`, also into another cell or world.
bool scriptMoveTo(RE::TESObjectREFR* ref, RE::TESObjectREFR* target);
// The same, `dx dy dz` units away from `target`, keeping its own angles. Unlike SetPosition
// it moves a dead actor's ragdoll too (Dec 20 test: SetPosition left the body lying where it was).
bool scriptMoveNear(RE::TESObjectREFR* ref, RE::TESObjectREFR* target, float dx, float dy, float dz);
// ObjectReference.BlockActivation(blocked, hideActivateText): nobody can use it while blocked.
bool scriptBlockActivation(RE::TESObjectREFR* ref, bool blocked, bool hideText);
// Actor.SnapIntoInteraction(furniture): the actor is put into the furniture at once.
bool scriptSnapInto(RE::Actor* actor, RE::TESObjectREFR* furniture);
// Actor.SwitchToPowerArmor(frame): the actor is put into that power armor frame at once;
// with no frame (null) it gets out, and the frame stands where it got out.
bool scriptSwitchToPowerArmor(RE::Actor* actor, RE::TESObjectREFR* frame);
// ObjectReference.Activate(by, abDefaultProcessingOnly = true): `by` uses `ref` the game's
// own way (an actor and a power armor frame: it climbs in). A block on `ref` doesn't stop it.
bool scriptActivateBy(RE::TESObjectREFR* ref, RE::TESObjectREFR* by);

// ObjectReference.Activate(by, abDefaultProcessingOnly = false): `by` uses `ref` and the
// scripts on `ref` hear of it (OnActivate), as when a player's character presses a switch
// or disarms a trap (switches.h).
bool scriptUseBy(RE::TESObjectREFR* ref, RE::TESObjectREFR* by);
// Actor.OpenInventory(abForceOpen = true): the trade window with what `actor` carries opens
// for our own character, whatever it thinks of us (allies.h: the host's companion).
bool scriptOpenInventory(RE::Actor* actor);
// Actor.SetUnconscious(on): a turret or robot is switched off (on) or on again.
bool scriptSetUnconscious(RE::Actor* actor, bool on);

// More of the game's own script calls, for the modules that run the host's NPCs. Game
// thread. Each returns whether the call could be sent, not whether it did anything.
// Places a new actor of record `baseForm` at our own character (ObjectReference.
// PlaceActorAtMe); `done` runs on the game thread with the new reference's id, 0 = failed.
bool placeActor(std::uint32_t baseForm, std::function<void(std::uint32_t)> done);
bool scriptEnable(RE::TESObjectREFR* ref, bool on);
// Whether a script of that name (or one extending it) is attached to the reference. Any thread.
bool hasScript(RE::TESObjectREFR* ref, const char* className);
bool scriptDelete(RE::TESObjectREFR* ref);
// ObjectReference.PlayImpactEffect: from that node of `from`, along the direction given (world axes), the game looks
// for a surface within `length` units and plays the set's effect for that surface there (mark, dust, sound).
bool scriptPlayImpact(RE::Actor* from, RE::BGSImpactDataSet* set, const char* node, float dx, float dy, float dz, float length);
bool scriptRestrain(RE::Actor* actor, bool on);
// Actor.StartCombat(target, abPreferredTarget = true): the enemy turns on this target.
bool scriptStartCombat(RE::Actor* enemy, RE::Actor* target);
// Loose objects (objects.h). Angles are degrees, as the game's scripts take them.
// ObjectReference.PlaceAtMe(base): a new instance of record `baseForm` at our character;
// `done` runs on the game thread with the new reference's id, 0 = failed.
// The same through the engine itself, at a place and with angles (radians). Returns the
// new reference's id, 0 when the engine made none.
std::uint32_t placeObjectAt(std::uint32_t baseForm, const RE::NiPoint3& pos, const RE::NiPoint3& angle);
bool placeObject(std::uint32_t baseForm, std::function<void(std::uint32_t)> done);
// ObjectReference.PlaceAtMe(base) on any reference: a new instance of record `baseForm`
// where `at` is. An explosion record goes off there (throwables.h).
bool scriptPlaceAtMe(RE::TESObjectREFR* at, std::uint32_t baseForm);
// ObjectReference.TranslateTo: the game glides it there at `speed` units a second.
bool scriptTranslateTo(RE::TESObjectREFR* ref, float x, float y, float z, float ax, float ay, float az, float speed);
bool scriptStopTranslation(RE::TESObjectREFR* ref);
bool scriptSetPosition(RE::TESObjectREFR* ref, float x, float y, float z);
// The engine's own equip on any actor: given and equipped (built with the item's parts),
// or taken off and out of its inventory. Game thread.
bool equipItemLike(RE::Actor* a, const EquippedItem& item);
bool takeOffItem(RE::Actor* a, std::uint32_t formId);
// Power armor wear (suit.h). Whether the actor carries the item; and the engine's own equip
// or unequip of an item it carries, which stays in its inventory either way (a broken armor
// piece comes off the frame but stays with it).
bool carriesItem(RE::Actor* a, std::uint32_t formId);
bool wearCarried(RE::Actor* a, std::uint32_t formId, bool on);
bool scriptSetAngle(RE::TESObjectREFR* ref, float ax, float ay, float az);
// 1 = dynamic (the game's physics moves it), 2 = keyframed (gravity and bumps leave it alone).
bool scriptSetMotionType(RE::TESObjectREFR* ref, int type);
// Actor.HasDetectionLOS(target): does `viewer` see `target`? `done` runs on the game
// thread; `answered` is false when the call gave no yes/no (refused, cancelled).
bool scriptHasSight(RE::Actor* viewer, RE::Actor* target, std::function<void(bool answered, bool sees)> done);
// Breakable things (destruction.h). ObjectReference.GetCurrentDestructionStage(): `done`
// runs on the game thread; `answered` is false when the call gave no number.
// ObjectReference.DamageObject(damage): the game's own damage, with its fire and explosions.
bool scriptDestructionStage(RE::TESObjectREFR* ref, std::function<void(bool answered, int stage)> done);
bool scriptDamageObject(RE::TESObjectREFR* ref, float damage);
// Limbs (gore.h). Actor.IsDismembered(part): is that body part off ("" = any)? `done` runs
// on the game thread; `answered` is false when the call gave no yes/no.
// Actor.Dismember(part, abForceExplode, abForceDismember = true, abForceBloodyMess): the
// game's own dismemberment, whatever the odds of the body part say.
bool scriptIsDismembered(RE::Actor* actor, const char* part, std::function<void(bool answered, bool off)> done);
bool scriptDismember(RE::Actor* actor, const char* part, bool explode);
// The same with abForceBloodyMess: the body part bursts the way the Bloody Mess perk does it
// (combat_fx.h).
bool scriptBloodyMess(RE::Actor* actor, const char* part);
// ObjectReference.PushActorAway(actor, force) on `from`: `actor` is knocked off its feet,
// away from where `from` is (combat_fx.h).
bool scriptPushAway(RE::TESObjectREFR* from, RE::Actor* actor, float force);
// Chems (fx.h). Actor.EquipItem(item, abPreventRemoval = false, abSilent = true) with a
// chem, a drink or food (ALCH): the actor is given one and takes it.
bool scriptUseItem(RE::Actor* actor, std::uint32_t alchForm);
// Actor.DoCombatSpellApply(spell, target): the spell's effects land on `target` as if
// `caster` had hit it with them (legendary.h: an enemy's power-up on itself).
bool scriptApplySpell(RE::Actor* caster, std::uint32_t spellForm, RE::TESObjectREFR* target);
// A Bool property of the script `className` bound to a running magic effect (legendary.h:
// AbLegendaryScript.PoweredUp). Reading: nullopt when the effect has no such script or
// property. Writing: false when it could not be written. Game thread.
std::optional<bool> effectScriptBool(RE::ActiveEffect* effect, const char* className, const char* property);
bool setEffectScriptBool(RE::ActiveEffect* effect, const char* className, const char* property, bool value);

}  // namespace wp::plugin
