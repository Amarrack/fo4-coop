#pragma once
// Wire protocol. Every packet = 1 byte MsgType + the message body, bit-packed.
// Bump kProtocolVersion whenever any layout here changes.
#include <cstdint>
#include <optional>
#include <string>
#include <variant>
#include <vector>

#include "wp/types.h"

namespace wp {

inline constexpr std::uint16_t kProtocolVersion = 35;  // 35: the Dec 23 and Dec 24 rounds in one build (their branches called themselves 33 and 34):
                                                       //     CampaignMark (which co-op game this is, and "the host's game was just saved");
                                                       //     StateCheck / StateFix (a guest's game is compared with the host's every few
                                                       //     seconds and what differs is put right without a reload);
                                                       //     Trade (a trade window between two players); PartyPing (a spot or an enemy
                                                       //     marked for the party);
                                                       //     a guest who drops out comes back into the same seat (Hello and Welcome carry
                                                       //     the session's number and the seat's key; Welcome names the host's player id);
                                                       //     the session goes on when the host leaves (Succession, HandoverState, HostHandover);
                                                       //     PartyScaling (the host's enemy scaling rules for the party size);
                                                       //     Hello.dlc, Welcome.dlc/dlcRule/plugins (who owns which DLC is checked on joining; ids
                                                       //     are matched by plugin name, see load_order.h); RejectReason::DlcMismatch;
                                                       //     PartyVote (a party vote before a story choice that shuts a faction out for good);
                                                       //     AllyEvent (pacified and commanded creatures, who a companion follows, what
                                                       //     it carries, who can't die: the same in every game);
                                                       //     ZoneStates (the level each area's enemies are rolled at and when it refills are the
                                                       //     host's), PlaceStates (which places count as cleared), NpcLoot (what the host's
                                                       //     living NPCs carry), ActorFate (who died where the host's game was not looking),
                                                       //     Stewards and NpcClaim (which player's game runs the NPCs of an area the host
                                                       //     has not loaded);
                                                       //     HazardSpawn (fire, gas and radiation left behind by a weapon or a trap burn in
                                                       //     every game); Shots are now sent by the plugin (same layout as before);
                                                       //     SuitWear (a player's power armor: fusion core charge, the pieces still on it,
                                                       //     its jetpack firing); Paper (a holotape or note one player finds or plays,
                                                       //     the whole party gets);
                                                       //     PlayerStatus (a player's crippled limbs, radiation, addictions, illnesses and
                                                       //     the perks its stand-in is given), CombatFx (a player staggered or knocked
                                                       //     down, a perk of its that went off, what its weapon's hit set off)
                                                       // 32: FactionState (bounties and factions turned hostile are the same for the whole party);
                                                       //     StoryEvent (who talks to whom, what a talk changed in the world, the host's
                                                       //     scripted scenes, what was made at a crafting station);
                                                       //     WorldSwitch (traps and mines disarmed or set off, switches and buttons used,
                                                       //     turrets and robots switched off or turned at a terminal, things a
                                                       //     terminal switches on or off);
                                                       //     SettlementFact (settlement ratings and ownership, settler jobs, wires, switches,
                                                       //     built turrets, companion affinity: the host's are everyone's);
                                                       //     PlayerFx (a player's light, chems and slowed time), LimbsOff (limbs
                                                       //     shot off an actor), Mutation (the host's legendary enemy mutated);
                                                       //     WorldState carries the host's date, its weather region and how long ago it
                                                       //     saw the sky; TimeSkip (sleeping and waiting pass the time for the whole
                                                       //     party); MapMarkers (a place one player finds is on everyone's map)
                                                       //     StateCheck / StateFix (a guest's game is compared with the host's every few
                                                       //     seconds and what differs is put right without a reload)
                                                       //     Trade (a trade window between two players); PartyPing (a spot or an enemy
                                                       //     marked for the party)
                                                       // 31: LockState (a lock opened by a terminal, a pick or a key is open for everyone);
                                                       //     Encounter (the host's random encounter runs in every guest's game too);
                                                       //     QuestReward (what a talk or a quest hands one player, every player gets)
                                                       // 30: Thrown (grenades and mines fly, lie and blow up the same for everyone)
                                                       // 29: WorkshopChange (settlement building: placed, moved, scrapped, stored)
                                                       // 28: KillXp (kill XP paid to every player); Collected.ref (the world's copy
                                                       //     of a picked-up collectible goes for everyone); CatchUp (after a loading
                                                       //     screen, what changed meanwhile is told again)
                                                       //     ContainerItem.mods (a weapon's or armour's parts in container/body contents);
                                                       //     NpcGear (what the host's living NPCs wear and hold)
                                                       // 25: RadioLine.liveMs (only heard stations are put in step)
                                                       // 23: ContainerContents/ContainerChange may name a body by the host's id (FF ids too)
                                                       // 22: QuestProgress (quest stages, objectives and completions shared)
                                                       // 21: skin tone, body tint and face tint layers in Appearance
                                                      // 20: Dec 20 merge of PRs 18-23 (itemOf + trigger box broadcast)
                                                      // 19: ObjectState.itemOf (a copy of someone's dropped item moved
                                                      // by another player names the dropper's id, not the mover's copy)
                                                      // 19: the host tells guests every trigger box it ran
                                                      // 18: Dec 20 merge of collectibles, doors, XP, dropped items,
                                                      // triggers, carried bodies, menus, destruction, furniture

enum class MsgType : std::uint8_t {
    Hello = 1,
    Welcome,
    Reject,
    PlayerJoined,
    PlayerLeft,
    Heartbeat,
    ActorSnapshot,
    OwnershipChange,
    InteractRequest,
    InteractResult,
    HitEvent,
    Chat,
    Appearance,
    Equipment,
    Ping,
    Pong,
    AnimEvent,
    NpcSpawn,
    NpcGone,
    SnapshotBatch,
    ObjectMoves,
    ObjectRest,
    ObjectGone,
    Shots,
    WorldState,
    PlayerLife,
    StimpakRequest,
    StimpakUsed,
    RespawnRequest,
    PartyRespawn,
    PlayerArea,
    ContainerChange,
    ContainerContents,
    Collected,
    OpenState,
    TriggerEnter,
    Destruction = 60,  // fixed number: other branches add types after ContainerContents
    QuestProgress = 61,  // fixed number, for the same reason
    RadioLine = 62,      // fixed number, for the same reason
    KillXp = 63,         // fixed number, for the same reason
    CatchUp = 64,        // fixed number, for the same reason
    NpcGear = 70,        // fixed number, kept apart from other branches' new types
    WorkshopChange = 72, // fixed number, for the same reason
    Thrown = 73,         // fixed number, for the same reason
    QuestReward = 74,    // fixed number, for the same reason
    LockState = 80,      // fixed number, for the same reason
    Encounter = 81,      // fixed number, for the same reason
    FactionState = 96,   // fixed number, for the same reason
    StoryEvent = 90,     // fixed number, for the same reason
    WorldSwitch = 92,    // fixed number, for the same reason (90 is taken by another branch of this round)
    SettlementFact = 100, // fixed number, for the same reason (100-109 kept for settlements and companions)
    PlayerFx = 110,      // fixed number, far from the other Dec 23 branches' new types (90-99)
    LimbsOff = 111,      // fixed number, for the same reason
    Mutation = 112,      // fixed number, for the same reason
    TimeSkip = 120,      // fixed number, for the same reason
    MapMarkers = 121,    // fixed number, for the same reason
    CampaignMark = 130,  // fixed number, for the same reason (130-139 kept for saves)
    StateCheck = 160,    // fixed number, clear of the other Dec 23 branches' new types (90-152)
    StateFix = 161,      // fixed number, for the same reason
    Trade = 140,         // fixed number, for the same reason (140-149 kept for trading and pings)
    PartyPing = 141,     // fixed number, for the same reason
    Succession = 150,    // fixed number, for the same reason (150-159 kept for rejoining and host handover;
                         // 130 and 140-141 are taken by other branches of this round)
    HandoverState = 151, // fixed number, for the same reason
    HostHandover = 152,  // fixed number, for the same reason
    PartyScaling = 170,  // fixed number, for the same reason (130-169 are taken by other open branches)
    PartyVote = 138,     // fixed number, for the same reason
    AllyEvent = 210,     // fixed number, for the same reason (210-219 kept for allies and called-in help)
    ZoneStates = 180,    // fixed numbers 180-189: enemy levels, loot, area resets, far-off areas
    PlaceStates = 181,
    NpcLoot = 182,
    ActorFate = 183,
    Stewards = 184,
    NpcClaim = 185,
    HazardSpawn = 200,   // fixed number (200-209 kept for shots, sounds and hazards)
    SuitWear = 220,      // fixed number; 220-229 are this branch's (other open branches: 130-210)
    Paper = 221,         // fixed number, for the same reason
    PlayerStatus = 190,  // fixed number: 190-199 are this branch's, the other Dec 24 branches have their own tens
    CombatFx = 191,      // fixed number, for the same reason
};

enum class RejectReason : std::uint8_t {
    ProtocolMismatch = 1,
    GameVersionMismatch,
    ModVersionMismatch,
    LoadOrderMismatch,
    SessionFull,
    Banned,
    Malformed,
    DlcMismatch,   // the players own different DLC and the host's rule (dlc_rule) doesn't allow that
};

enum class InteractAction : std::uint8_t {
    OpenDoor = 1,
    CloseDoor,
    Unlock,
    TakeFromContainer,
    PickUp,
    ActivateTerminal,
};

// Guest -> host, first message on a new connection.
struct Hello {
    std::uint16_t protocol = kProtocolVersion;
    std::string   gameVersion;     // e.g. "1.11.240"
    std::string   modVersion;      // e.g. "0.1.0"
    std::uint64_t loadOrderHash = 0;
    std::string   name;
    // Coming back (see Welcome::session): the number of the session we were in and the key
    // of our seat in it, both 0 on a first join. A host that runs that session gives us the
    // same player id again. `resume`: our game went on running since we dropped out, so it
    // has everything it was told up to then; false = it was started or loaded again.
    std::uint64_t session = 0;
    std::uint64_t key = 0;
    PlayerId      was = kNoPlayer;   // the player id we had in it
    bool          resume = false;
    // The UDP port our game would listen on if the session were handed to us (direct IP;
    // over Steam the host knows our address already). 0 = we can't host.
    std::uint16_t listenPort = 0;
    std::uint8_t  dlc = 0;         // which official DLC this game has loaded (one bit per wp::Dlc, load_order.h)
};

// One plugin of a load order: the number the game gave it (full plugins 00..FD, light
// ones their own 000..FFF behind FE) and its file name.
inline constexpr std::size_t kMaxPlugins = 4500;
inline constexpr std::size_t kMaxPluginName = 160;
struct PluginEntry {
    std::uint16_t index = 0;
    bool          light = false;
    std::string   name;
    bool          operator==(const PluginEntry&) const = default;
};

struct PlayerInfo {
    PlayerId    id = kNoPlayer;
    std::string name;
};

// Host -> guest, accepted.
constexpr std::uint8_t kDifficultyNormal = 2;
constexpr std::uint8_t kDifficultySurvival = 6;  // Game.GetDifficulty(): 6 is Survival (5 is the old pre-patch Survival)

struct Welcome {
    PlayerId                yourId = kNoPlayer;
    NetId                   yourAvatar = kInvalidNetId;
    Tick                    hostTick = 0;
    // The host's game difficulty (0 Very Easy .. 4 Very Hard, 6 Survival). It owns the
    // session: guests are switched to it and kept there until they leave.
    std::uint8_t            difficulty = kDifficultyNormal;
    std::vector<PlayerInfo> players;  // everyone already in the session
    // Which player is the host. 0 in a session nobody handed over; after a handover the new
    // host keeps the id it had as a guest, so nobody is renumbered.
    PlayerId                hostId = kHostPlayer;
    // The session's own number (it stays the same through a handover) and the key of our
    // seat. Sent back in Hello to come back as the same player: after a lost connection, a
    // crash, or when the session moved to another host.
    std::uint64_t           session = 0;
    std::uint64_t           key = 0;
    // We came back into a seat we held before, and said our game went on running: the host
    // told us only what happened while we were away.
    bool                    resumed = false;
    // The host's DLC (as Hello::dlc), its rule for guests with other DLC (wp::DlcRule) and
    // its whole load order: the guest matches record ids to its own by plugin name.
    std::uint8_t             dlc = 0;
    std::uint8_t             dlcRule = 0;
    std::vector<PluginEntry> plugins;
};

struct Reject {
    RejectReason reason = RejectReason::Malformed;
    std::string  detail;
};

struct PlayerJoined { PlayerInfo player; NetId avatar = kInvalidNetId; };
struct PlayerLeft   { PlayerId id = kNoPlayer; };
struct Heartbeat    { Tick tick = 0; };
// Round-trip measurement (unreliable). The receiver answers a Ping with a Pong that
// echoes both fields, so the sender needs no clock agreement with the other side.
struct Ping         { std::uint32_t seq = 0; std::uint32_t sentMs = 0; };
struct Pong         { std::uint32_t seq = 0; std::uint32_t sentMs = 0; };

// Movement state of one actor, sent by its owner (unreliable channel).
struct ActorSnapshot { ActorState state; };

// Host -> all: `id` is now simulated by `owner`.
struct OwnershipChange {
    NetId    id = kInvalidNetId;
    PlayerId owner = kNoPlayer;
};

// Guest -> host: please do `action` on world reference `refForm`.
// Runtime-created references (FF-prefixed FormIDs) differ per machine and need
// host-assigned NetIds instead: Phase 1 work, not handled yet.
struct InteractRequest {
    std::uint16_t  requestId = 0;
    std::uint32_t  refForm = 0;    // world reference FormID (same on every machine with the same load order)
    InteractAction action = InteractAction::OpenDoor;
    std::uint32_t  itemForm = 0;   // for TakeFromContainer
    std::uint16_t  count = 0;
};

// Host -> all: outcome. Only the requester cares about requestId.
struct InteractResult {
    std::uint16_t  requestId = 0;
    std::uint32_t  refForm = 0;
    InteractAction action = InteractAction::OpenDoor;
    PlayerId       by = kNoPlayer;
    bool           accepted = false;
};

// Attacker -> target's owner (via host): a hit to validate and apply.
struct HitEvent {
    NetId         attacker = kInvalidNetId;
    NetId         target = kInvalidNetId;
    std::uint32_t weaponForm = 0;
    std::uint8_t  limb = 0;
    float         damage = 0;
};

struct Chat {
    PlayerId    from = kNoPlayer;
    std::string text;
};

// A one-off animation event an actor's owner saw on its own machine (jump, attack,
// weapon draw, reload ...), replayed on that actor's stand-in everywhere else.
// Reliable and ordered: a lost "attack start" would leave the stand-in out of step.
inline constexpr std::size_t kMaxAnimEventName = 64;
struct AnimEvent {
    NetId         actor = kInvalidNetId;
    std::string   name;
    // When it happened, on its owner's clock (the tick its snapshots carry), so a receiver
    // can play it at the same moment of the movement it shows, not when the packet came.
    Tick          tick = 0;
    // Counts up per actor. An event travels reliably and, right away, a few more times
    // unreliably (`fast`, not sent: it only picks the channel), so a lost packet doesn't
    // wait for the reliable resend. Receivers drop the copies by this number.
    std::uint16_t seq = 0;
    bool          fast = false;
};

// Host -> all: from now on the host sends snapshots and animation events for this
// actor of its world, and every guest shows its own copy of that actor the same way.
// `refForm` is the reference's FormID, the same on every machine with the same load
// order and save. Sent again to players who join later.
struct NpcSpawn {
    NetId         id = kInvalidNetId;
    std::uint32_t refForm = 0;
    std::uint32_t baseForm = 0;   // the record it is placed from, to notice a different actor behind the same id
};
// Host -> all: no more snapshots for it (it left the host's loaded area). Guests give
// their copy back to their own game.
struct NpcGone { NetId id = kInvalidNetId; };

// Several actors' states in one packet. A sender puts every state of a tick in as few
// packets as it can, and repeats the states of the last updates in front of the new ones
// (oldest first), so one lost packet loses nothing: the receiver drops what it has.
inline constexpr std::size_t kMaxBatchStates = 64;
struct SnapshotBatch { std::vector<ActorState> states; };

// A loose object of the world (an item lying around, a movable static) that physics is
// moving on its owner's PC. `owner` is the player whose game moves it; `ref` is the
// reference id in that player's game and `base` the record it is an instance of, so the
// others can find their own copy (same id and record) or place one. Angles are the game's
// own (radians around x, y, z).
// base 0: a body someone carries; ref is then the HOST's id of that actor and pos where
// its centre bone is (the plugin's objects.cpp, body_carry).
struct ObjectState {
    PlayerId      owner = kNoPlayer;   // filled in by the host for what guests send
    std::uint32_t ref = 0;
    std::uint32_t base = 0;
    Vec3          pos;
    Vec3          angle;
    Vec3          vel;                 // units per second, for the receiver's glide
    // How many of the item lie there as one pile (a dropped stack of 50 rounds is one
    // reference holding 50). 0 = not known / one.
    std::uint16_t count = 0;
    // Whose id `ref` is, when it is not the sender's own: the sender moves its copy of an
    // item another player dropped, and names that player's item (their id), so nobody takes
    // the sender's copy for a new item of the sender's and places another one (Dec 20 test:
    // the host carried its copy of the guest's dropped food, the guest then saw two).
    // kNoPlayer = the sender's own id.
    PlayerId      itemOf = kNoPlayer;
    bool operator==(const ObjectState&) const = default;
};
inline constexpr std::size_t kMaxBatchObjects = 32;
// While it moves: unreliable, many times a second.
struct ObjectMoves { std::vector<ObjectState> objects; };
// Where it came to rest: reliable, once.
struct ObjectRest { std::vector<ObjectState> objects; };
// It is gone from its owner's world (picked up, deleted): the others remove their copy.
struct ObjectGone {
    PlayerId      owner = kNoPlayer;
    std::uint32_t ref = 0;
};

// One projectile leaving a weapon, as its shooter's own game launched it: the others show
// theirs from the same point in the same direction. `shooter` is the actor that fired (a
// player's character, or one of the host's NPCs); `seq` counts up per shooter and is given
// by the session when the shot is sent. Records are FormIDs (same load order everywhere).
struct Shot {
    NetId         shooter = kInvalidNetId;
    Tick          tick = 0;        // when, on the shooter's clock (as its snapshots)
    std::uint16_t seq = 0;
    std::uint32_t weapon = 0;      // WEAP
    std::uint32_t ammo = 0;        // AMMO
    std::uint32_t projectile = 0;  // PROJ: what flies
    Vec3          origin;
    Vec3          dir;             // unit length
    float         speed = 0.0f;    // units per second
    bool operator==(const Shot&) const = default;
};
// Where a shot landed in its shooter's game. A shot can land more than once (it went
// through something): `index` counts its impacts. `target` is the reference that was
// hit, 0 for the world itself.
struct ShotImpact {
    NetId         shooter = kInvalidNetId;
    std::uint16_t seq = 0;         // the shot's
    std::uint8_t  index = 0;
    std::uint32_t target = 0;
    Vec3          point;
    Vec3          normal;          // of the surface, unit length
    bool operator==(const ShotImpact&) const = default;
};
inline constexpr std::size_t kMaxBatchShots = 24;
// Sent reliably and, at once, a second time unreliably (`fast`, not sent: it only picks
// the channel), so a lost packet doesn't hold a shot back until the resend.
struct Shots {
    std::vector<Shot>       shots;
    std::vector<ShotImpact> impacts;
    bool                    fast = false;
};

// A player's look from character creation, applied to their stand-in on other PCs.
// Forms are FormIDs, valid because the handshake requires matching load orders.
inline constexpr std::size_t kMaxHeadParts = 24;
inline constexpr std::size_t kMaxRegionSliders = 64;
inline constexpr std::size_t kMaxMorphSliders = 512;
inline constexpr std::size_t kMaxBoneSliders = 128;

struct BoneSlider {
    std::uint32_t key = 0;
    float         t[9] = {};  // position, rotation, scale (x, y, z each)
};

inline constexpr std::size_t kMaxTintLayers = 128;

// One face tint layer from character creation (skin tone, lipstick, brows, scars ...).
// `id` names the race's tint template entry; `type` is BGSCharacterTint::EntryType
// (0 mask, 1 palette, 2 texture). Palette layers also carry a colour.
struct TintLayer {
    std::uint8_t  type = 0;
    std::uint16_t id = 0;
    std::uint8_t  value = 0;    // strength, 0..100
    std::uint32_t color = 0;    // palette only: packed colour as the game keeps it
    std::uint16_t swatch = 0;   // palette only: which swatch was picked
    bool operator==(const TintLayer&) const = default;
};

struct Appearance {
    NetId                      avatar = kInvalidNetId;
    bool                       female = false;
    std::uint32_t              race = 0;
    std::vector<std::uint32_t> headParts;      // hair, beard, eyes, brows, head ...
    std::uint32_t              hairColor = 0;
    std::uint32_t              facialHairColor = 0;
    std::uint32_t              faceDetails = 0;  // texture set
    float                      morphWeight[3] = {};  // body shape triangle: thin, muscular, large
    float                      height = 1.0f;
    std::vector<float>         regionSliders;
    std::vector<std::pair<std::uint32_t, float>> morphSliders;
    std::vector<BoneSlider>    boneSliders;
    std::uint8_t               bodyTint[4] = {};  // body skin colour, RGBA (all 0 = unknown)
    std::vector<TintLayer>     tints;             // face tint layers, skin tone included
    std::uint32_t              revision = 0;     // local bookkeeping, not sent
};

inline constexpr std::size_t kMaxEquipped = 40;
inline constexpr std::size_t kMaxModsPerItem = 32;

struct EquippedItem {
    std::uint32_t              form = 0;  // ARMO, WEAP ...
    std::vector<std::uint32_t> mods;      // OMOD FormIDs attached to this instance
    bool operator==(const EquippedItem&) const = default;
};

// Everything a player has equipped. Sent whole on every change.
struct Equipment {
    NetId                     avatar = kInvalidNetId;
    std::vector<EquippedItem> items;
    std::uint32_t             revision = 0;  // local bookkeeping, not sent
};

// Host -> guests: what one of the host's actors wears and holds (weapon and armour, each
// with its parts), so a guest's copy of a raider carries the same gun and armour as the
// host's (Dec 21 test: each PC rolled its own). Sent when it changes and every few seconds.
//
// An entry whose `form` is kActorPartsForm is not an item: its `mods` are the parts built
// into the actor itself, as an Automatron robot's head, arms, legs and weapons are (each
// game would otherwise roll or keep its own).
inline constexpr std::uint32_t kActorPartsForm = 0x00000007;   // the player's own record, which nothing wears
struct NpcGear {
    NetId                     npc = kInvalidNetId;
    std::vector<EquippedItem> items;
    bool                      operator==(const NpcGear&) const = default;
};

// The host's sky and clock: every guest shows the same weather at the same time of day.
// `weather` is the weather record now showing on the host (0 = unknown, leave alone);
// `gameHour` the host's hour of the day, 0..24 (negative = unknown); `timeScale` how many
// game minutes pass in a real one. `daysPassed` is the host's count of game days since
// its game began (negative = unknown) and `year`/`month`/`day` its date as the game keeps
// it (year 0 = unknown): with them a guest's calendar is the host's, not only its hour.
// `region` is the weather region that weather was seen in (0 = none or unknown) and
// `skyAgeSec` how long ago the host last stood under the open sky (0 = it does now): with
// them a guest can tell whether the host's weather is the weather of its own place and
// moment (the Glowing Sea's sky is not Sanctuary's; a storm the host walked indoors from
// an hour ago is not still raging).
struct WorldState {
    std::uint32_t weather = 0;
    float         gameHour = -1.f;
    float         timeScale = 0.f;
    float         daysPassed = -1.f;
    std::uint16_t year = 0;
    std::uint8_t  month = 0;
    std::uint8_t  day = 0;
    std::uint32_t region = 0;
    std::uint16_t skyAgeSec = 0;
    bool          operator==(const WorldState&) const = default;
};

// Sleeping and waiting. A player slept in a bed or waited `hours` in their own game. The
// game clock is the host's, so that alone passes no time: the player asks (a guest sends
// Asked to the host; the host tells everyone, with how many players have said yes, `have`
// of `need`). Lying down is the yes: once every player has slept or waited inside the
// time limit, the host's clock goes forward by the first asker's hours (Passed) and all
// clocks follow it. When the limit runs out first, nothing passes (Lapsed).
enum class TimeSkipPhase : std::uint8_t { Asked = 1, Passed, Lapsed };
inline constexpr float kMaxTimeSkipHours = 24.f;
struct TimeSkip {
    PlayerId      player = kNoPlayer;   // who asked first (the host fills it in for guests)
    TimeSkipPhase phase = TimeSkipPhase::Asked;
    float         hours = 0.f;
    std::uint8_t  have = 0, need = 0;   // Asked: players who said yes, players in the session
    bool          operator==(const TimeSkip&) const = default;
};
inline bool validTimeSkip(const TimeSkip& t) {
    return t.phase >= TimeSkipPhase::Asked && t.phase <= TimeSkipPhase::Lapsed && t.hours == t.hours && t.hours >= 0.f &&
           t.hours <= kMaxTimeSkipHours;
}

// Places on the map. A map marker became known in one player's game (kMarkerVisible: it
// shows on the map) or can be fast travelled to (kMarkerCanTravel): every other game marks
// its own the same way, so a place one player finds is on everyone's map. The host keeps
// what the party knows, for whoever joins later. `player`: whose game saw it (the host
// fills it in for guests); kNoPlayer marks what was known before, told to a late joiner.
inline constexpr std::uint8_t kMarkerVisible = 0x1, kMarkerCanTravel = 0x2;
inline constexpr std::size_t  kMaxMarkersPerMessage = 200;
struct MarkerState {
    std::uint32_t ref = 0;    // the map marker's reference
    std::uint8_t  flags = 0;  // kMarkerVisible | kMarkerCanTravel
    bool          operator==(const MarkerState&) const = default;
};
struct MapMarkers {
    PlayerId                 player = kNoPlayer;
    std::vector<MarkerState> markers;
    bool                     operator==(const MapMarkers&) const = default;
};

// Dying in co-op. A player whose character runs out of health goes down and stays down
// until a partner uses a stimpak on them. When every player is down at once, the host
// sends the whole party to a settlement (PartyRespawn). Nothing is reloaded.
//
// A player's character went down, or is up again without anyone's help (a save was
// loaded, the game got it up). A guest reports its own (the host fills in `player`); the
// host tells everyone, also who joins later.
struct PlayerLife {
    PlayerId player = kNoPlayer;
    bool     down = false;
    bool     operator==(const PlayerLife&) const = default;
};
// To the host: "I use one of my stimpaks on `target`". The host answers everyone with
// StimpakUsed, or says nothing when it can't be (the asker is down, no such player).
struct StimpakRequest { PlayerId target = kNoPlayer; };
// Host -> all: `by` used a stimpak on `target`. `revived`: the target was down and gets
// up; otherwise the target is only healed. `by` pays the stimpak when this arrives.
struct StimpakUsed {
    PlayerId target = kNoPlayer;
    PlayerId by = kNoPlayer;
    bool     revived = false;
    bool     operator==(const StimpakUsed&) const = default;
};
// To the host, from a player who is down: "I give up waiting": that player alone is
// sent to a settlement.
struct RespawnRequest {};
// Host -> all: go to `place` (a reference of the world, the same id on every PC: a
// settlement's workbench; 0 = the receiver's own fallback) and stand up there. `player`
// = kNoPlayer: everyone (the whole party was down); otherwise only that player (gave
// up). `number` counts these per session, for the logs.
struct PartyRespawn {
    PlayerId      player = kNoPlayer;
    std::uint32_t place = 0;
    std::uint16_t number = 0;
    bool          operator==(const PartyRespawn&) const = default;
};

// Which part of the world a player's character is in: the id of the interior cell it
// stands in (a house, a cellar, a vault), or of the worldspace when it is outdoors; 0 =
// not known. Coordinates only mean something inside one area, so a player's stand-in is
// shown only on the PCs whose own player is in the same area. A guest reports its own
// (the host fills in `player`); the host tells everyone, also who joins later.
struct PlayerArea {
    PlayerId      player = kNoPlayer;
    std::uint32_t area = 0;
    bool          operator==(const PlayerArea&) const = default;
};

// Something went into or came out of a container of the world (a box, a safe, a body)
// in one player's game: every other game does the same to its own, so everyone finds the
// same things left in it. `count` above zero: put in; below zero: taken out. `player` is
// who did it (the host fills it in for guests); kNoPlayer marks what happened earlier in
// the session, told to someone who joins later.
struct ContainerChange {
    PlayerId      player = kNoPlayer;
    std::uint32_t container = 0;   // the container's reference
    std::uint32_t item = 0;        // the item's record
    std::int32_t  count = 0;
    bool          operator==(const ContainerChange&) const = default;
};

// Everything a container of the world holds in one game. The host's game is the one that
// counts: a guest makes its own container hold exactly this, so two players can't both
// loot the same things from "their" copy of a box. Told when a player comes near the
// container and again whenever what it holds changes.
// Where the host's game has not loaded the container (a guest ran off), the guest tells
// what its own holds instead: the host keeps that, passes it on, and makes its own
// container hold it when it gets there. `from` says whose game it was read in (the host
// fills it in for guests).
struct ContainerItem {
    std::uint32_t item = 0;    // the item's record
    std::int32_t  count = 0;
    // A weapon's or armour's parts (OMOD records, sorted), when its stack has its own build:
    // the same record with other parts is another entry (Dec 21 test: both bodies of a
    // raider held a "Pipe", built differently on each PC, so the loot showed another gun).
    std::vector<std::uint32_t> mods;
    bool          operator==(const ContainerItem&) const = default;
};
inline constexpr std::size_t kMaxContainerItems = 600;
struct ContainerContents {
    std::uint32_t              container = 0;   // the container's reference
    std::vector<ContainerItem> items;
    PlayerId                   from = kNoPlayer;
    bool                       operator==(const ContainerContents&) const = default;
};

// A magazine or a bobblehead someone collected: what it gives (a magazine's perk, a
// bobblehead's bonus) is given to every player, each in their own game. The host keeps the
// list for the whole session, starting with what its own save already has, and tells it to
// whoever joins later. Each record counts once per session. `player` is who found it (the
// host fills it in for guests); kNoPlayer = the host's save had it before the session.
// `ref` is the world's copy it was picked up from (0: out of a container, or not known):
// every other game switches its own copy of that reference off, so nobody can pick the
// same bobblehead up a second time (Dec 21 test: the guest did, and had two). A pick-up of
// a record the party already has still travels when it names a reference, for that alone.
struct Collected {
    PlayerId      player = kNoPlayer;
    std::uint32_t item = 0;   // the magazine's (BOOK) or bobblehead's (MISC) record
    std::uint32_t ref = 0;    // the world reference it was picked up from, 0 = none
    bool          operator==(const Collected&) const = default;
};
// A door, a fridge, a box lid or anything else in the world that opens and closes was
// opened (`open`) or closed by a player: every other game does the same to its own, so
// everyone sees it swing. `player` is who did it (the host fills it in for guests);
// kNoPlayer marks how things stand from before, told to someone who joins later.
struct OpenState {
    PlayerId      player = kNoPlayer;
    std::uint32_t ref = 0;         // the door's / container's reference
    bool          open = false;
    bool          operator==(const OpenState&) const = default;
};
// The lock of a door, a gate, a safe, a container or a terminal was opened (by a terminal,
// a lockpick, a key or a script) or locked again in one player's game: every other game
// does the same to its own, so nobody stands in front of a gate that is locked only on
// their screen. `player` is whose game saw it (the host fills it in for guests); kNoPlayer
// marks how things stand from before, told to someone who joins later.
struct LockState {
    PlayerId      player = kNoPlayer;
    std::uint32_t ref = 0;         // the locked thing's reference
    bool          locked = false;
    bool          operator==(const LockState&) const = default;
};
// How a faction stands towards the party, or towards another faction, changed in one
// player's game: a bounty (crime gold) with a town's guards, a faction made the player's
// enemy or expelling them, two factions set at war or at peace by a quest. The party
// shares one standing, so every other game sets the same. `other` is 0 for the stance
// towards the players (flags, bounty); otherwise it is the second faction and `reaction`
// is how `faction` treats it. `player` is whose game saw it (the host fills it in for
// guests); kNoPlayer marks how things stand in the host's game, told to who joins later.
struct FactionState {
    static constexpr std::uint8_t kExpelled = 1, kEnemy = 2;   // flags
    PlayerId      player = kNoPlayer;
    std::uint32_t faction = 0;
    std::uint32_t other = 0;
    std::uint8_t  flags = 0;        // other == 0: kExpelled | kEnemy
    std::uint32_t violent = 0;      // other == 0: bounty for violent crimes
    std::uint32_t nonViolent = 0;   // other == 0: bounty for theft, trespass, pickpocketing
    std::uint8_t  reaction = 0;     // other != 0: 0 neutral, 1 enemy, 2 ally, 3 friend
    bool          operator==(const FactionState&) const = default;
};
// Talks, scripted scenes and crafting: small pieces of news that every game should hear.
//  - TalkBegan / TalkEnded: `player` talks to an NPC (a = the NPC's reference by the host's
//    id, 0 when not known; b = the NPC's record). Sent again every few seconds while the
//    talk lasts, so a talk whose end was never told runs out by itself on the others.
//  - WorldValue: one of the game's global variables (a = its form) got the value `value`
//    in `player`'s game during a talk or a scene: every game sets its own the same. The
//    host remembers the last value of each, for whoever joins later.
//  - Scene: the host's game plays (value 1) or ended (value 0) the scripted scene a, now
//    in phase b. Only the host tells these; a guest's game starts or ends the same scene.
//  - Made: `player` made b of the item a at a crafting station (value 0), or changed the
//    parts of its item a there (value 1). For the others' screens.
enum class StoryKind : std::uint8_t { TalkBegan = 1, TalkEnded = 2, WorldValue = 3, Scene = 4, Made = 5 };
struct StoryEvent {
    PlayerId      player = kNoPlayer;
    StoryKind     kind = StoryKind::TalkBegan;
    std::uint32_t a = 0;
    std::uint32_t b = 0;
    float         value = 0.f;
    bool          operator==(const StoryEvent&) const = default;
};
inline bool validStoryEvent(const StoryEvent& e) {
    if (e.kind < StoryKind::TalkBegan || e.kind > StoryKind::Made) return false;
    if (e.value != e.value) return false;  // NaN
    switch (e.kind) {
        case StoryKind::WorldValue:
        case StoryKind::Scene: return e.a != 0;
        case StoryKind::Made: return e.a != 0 && e.b != 0;
        default: return true;
    }
}
// Something of the world was switched in one player's game, and every other game does the
// same to its own (switches.h). One message for the small things that only have a few
// states:
//  - Used: a player's character used a switch, a button, a lever, a valve or a piece of a
//    trap (disarming a tripwire or a pressure plate). The others' games have that player's
//    stand-in use theirs. An event: not told again to who joins later.
//  - MineDisarmed / MineExploded: a mine lying in the world is gone, picked up or blown up.
//  - Enabled: a fixture of the world (a laser grid, a force field, a light, a wall) was
//    switched on (value 1) or off (0) by a terminal or a script.
//  - ActorOff: a turret, a robot or anyone else was switched off (value 1, "unconscious")
//    or on again (0). ActorAggression: how it treats others (value 0-3; 3 = attacks
//    everyone, what "change targeting" at a turret terminal does). ActorKilled: it died by
//    a terminal's self-destruct in that player's game.
// `ref` is the reference in the host's game (an actor the host's game created has another
// id on a guest; the plugin translates). `player` is whose game saw it (the host fills it
// in for guests); kNoPlayer marks how things stand from before, told to someone who joins
// later or comes out of a loading screen.
enum class SwitchKind : std::uint8_t {
    Used = 1,
    MineDisarmed = 2,
    MineExploded = 3,
    Enabled = 4,
    ActorOff = 5,
    ActorAggression = 6,
    ActorKilled = 7,
};
struct WorldSwitch {
    PlayerId      player = kNoPlayer;
    std::uint32_t ref = 0;
    std::uint32_t base = 0;        // its record, so a different thing with the same id is left alone (0 = not checked)
    SwitchKind    kind = SwitchKind::Used;
    std::uint8_t  value = 0;
    bool          operator==(const WorldSwitch&) const = default;
};
inline bool validWorldSwitch(const WorldSwitch& s) {
    return s.ref && s.kind >= SwitchKind::Used && s.kind <= SwitchKind::ActorKilled;
}
// What the host remembers a switch under: the two ways a mine goes are one fact, a use is
// none (0).
inline std::uint8_t switchSlot(SwitchKind k) {
    switch (k) {
        case SwitchKind::Used: return 0;
        case SwitchKind::MineDisarmed:
        case SwitchKind::MineExploded: return 2;
        default: return static_cast<std::uint8_t>(k);
    }
}
// One thing that is so in a settlement (or about a companion), with the host's game as the
// truth: the host tells it, remembers it for whoever joins later and for a guest past a
// loading screen, and every guest makes its own game the same. A guest tells a wire it
// strung and a switch it flipped (passed on to everyone) and asks for a settler's job
// (only the host hears that; its game does it and then tells everyone how it stands).
//
// The subject is a reference named like in WorkshopChange: something built is (maker, ref
// in the maker's game); a reference of the world itself or an actor is (kNoPlayer, id in
// the host's game).
enum class FactKind : std::uint8_t {
    Value = 1,   // subject's actor value `a` is `value` (a workbench's ratings and ownership, a companion's affinity)
    Wire = 2,    // subject is a wire of record `a`, strung between x and y
    Open = 3,    // subject (a switch, a powered door, a gate that was built) is open/on when value != 0
    Assign = 4,  // subject (a bed, a crop, a guard post, a shop) belongs to actor x (x.ref 0: to nobody)
    Link = 5,    // subject, an actor a guest's game built (a turret), is actor x in the host's game
};
struct FactRef {
    PlayerId      maker = kNoPlayer;
    std::uint32_t ref = 0;
    bool          operator==(const FactRef&) const = default;
};
struct SettlementFact {
    PlayerId      player = kNoPlayer;  // whose game says so (the host fills it in for guests); kNoPlayer: from before
    FactKind      kind = FactKind::Value;
    FactRef       subject, x, y;
    std::uint32_t a = 0;
    float         value = 0.f;
    bool          operator==(const SettlementFact&) const = default;
};
// A guest's character walked into a trigger box of the world (the invisible boxes that
// start an ambush, wake creatures that burrow out of the ground, spawn an encounter or
// move a quest on). The guest's own game does NOT run it: it is sent to the host, whose
// game runs it as if the host's own character had walked in, so every encounter starts
// once, in the host's world, and reaches the guests like the rest of the host's actors.
// `slot`: where the game's trigger event holds the one who walked in (0 or 1; read from
// the guest's own event, so the host builds the same). The host fills in `player`.
// The other way, the host tells every guest each trigger box its game ran (its own
// character's walk-ins and the guests'): a guest's game runs it too, with its own
// character, so the creatures waiting in it wake up there as well (a radroach still
// buried in a guest's game is invisible and can't be killed: sixth Steam test). Those are
// the same actors as the host's (same ids), so nothing is doubled; anything such a box
// creates new in a guest's game is hidden there (npc_suppress_local).
struct TriggerEnter {
    PlayerId      player = kNoPlayer;
    std::uint32_t trigger = 0;     // the trigger box's reference
    std::uint8_t  slot = 1;
    bool          operator==(const TriggerEnter&) const = default;
};

// Something in the world that breaks in stages (an explosive barrel, a car, a gas pump, a
// fusion box...) reached destruction stage `stage` in a player's game: shot until it burns,
// then burnt down until it blew up. Every other game damages its own until it is at least
// that far, so it catches fire and explodes there too. `player` is who saw it happen (the
// host fills it in for guests); kNoPlayer marks how things stood from before, told to
// someone who joins later. Stages only go up.
struct Destruction {
    PlayerId      player = kNoPlayer;
    std::uint32_t ref = 0;    // the reference that breaks
    std::uint8_t  stage = 0;  // the game's destruction stage (0 = whole)
    bool          operator==(const Destruction&) const = default;
};

// Quest progress is the party's, not one player's (Nick, Dec 20: "if a quest completes for
// one player it completes for all and they each get the XP and any rewards").
// A quest moved on in one player's game: a stage was set, an objective was shown, done or
// failed, or the quest was completed. Every other game does the same to its own copy of
// the quest, with its own character, so each game runs the stage's script and pays its own
// player the quest's XP, items and caps. The host is the referee: it keeps the record of
// the session, passes each change on once (the same change heard again within a few
// seconds, as every game's copy of a chain of stages reports it, is dropped) and tells it
// to whoever joins later (`late`). `player` is who made it happen (the host fills it in for
// guests).
enum class QuestChange : std::uint8_t {
    Stage = 1,          // `value` = the stage number
    ObjectiveShown,     // `value` = the objective's index
    ObjectiveDone,
    ObjectiveFailed,
    Completed,          // the quest as a whole (value unused)
};
struct QuestProgress {
    PlayerId      player = kNoPlayer;
    std::uint32_t quest = 0;    // the quest's record (QUST)
    QuestChange   what = QuestChange::Stage;
    std::uint16_t value = 0;
    bool          late = false; // told to someone who joined after it happened
    bool          operator==(const QuestProgress&) const = default;
};
inline bool validQuestChange(QuestChange c) {
    return c >= QuestChange::Stage && c <= QuestChange::Completed;
}

// The radio is the party's (Nick, Dec 20: "we aren't hearing the same thing at the same
// time"). A station is a quest whose scenes play radio lines (a song, a DJ link, the news),
// and each line is picked at random by each game from the topic's lines. So every game
// played a different song, started at a different time.
// One radio line started in the host's game: scene `scene` (SCEN) started its radio action
// for topic `topic` (DIAL), from phase `phase`, with line `info` (INFO; 0 = the host's game
// picked it itself and we could not tell which). Each guest's game plays the same line of
// the same topic, and starts the scene over when it is not playing it at the same moment.
// Host to guests only; not kept for later joiners (a song cannot be joined half way).
struct RadioLine {
    std::uint32_t scene = 0;
    std::uint32_t topic = 0;
    std::uint32_t info = 0;
    std::uint16_t phase = 0;
    // 0: the line starts now, on a station the host hears (a guest's game plays the same line
    // when its own action starts). Otherwise: the host hears this line, which started this many
    // ms ago (most stations play to nobody: their lines start and end in one frame, and are not
    // sent); a guest who hears the same station puts it in step with this line.
    std::uint16_t liveMs = 0;
    bool          operator==(const RadioLine&) const = default;
};

// Kill XP is the party's (Nick, Dec 21: "If he kills something and i don't shoot or attack
// it i still want the XP and vice versa"). A player's game was paid `xp` kill XP for actor
// `actor` (the HOST's reference id of it). Every other game pays its own player the same,
// unless its own game already paid it for that actor (see plugin xp.h). A guest's word is
// passed on by the host to every other guest. Not kept for later joiners.
struct KillXp {
    PlayerId      player = kNoPlayer;
    std::uint32_t actor = 0;
    std::uint16_t xp = 0;
    bool          operator==(const KillXp&) const = default;
};
inline constexpr std::uint16_t kMaxKillXp = 5000;  // more than any one kill pays

// Host -> guests: how enemies scale with the number of players near a fight (see
// wp/scaling.h). Sent to whoever joins and whenever the host's setting changes. All zero =
// no scaling. Each game applies it to its own player's hits and counts the players itself.
struct PartyScaling {
    std::uint16_t healthStep = 0;     // percent of enemy health added per extra player
    std::uint16_t damageStep = 0;     // percent of enemy damage added per extra player
    std::uint16_t legendaryStep = 0;  // percent of legendary chance added per extra player
    std::uint16_t rangeMeters = 0;    // players within this of the fight count
    bool          operator==(const PartyScaling&) const = default;
};

// Quest rewards are the party's (Nick, Dec 22: "I got the caps and 50 fusion cells. The
// other player did not get those rewards"). Setting the same stage in every game pays what
// the stage's own script pays, but many rewards are handed over by the line of dialogue
// that was spoken (Preston's caps and fusion cells in Concord), and only one player has
// that talk. So a game whose player was handed `count` of `item` by a script, during a
// talk or as one of its quests moved on, says so, and every other game gives its own
// player the same, less what its own game handed over by itself (see plugin rewards.h).
// `quest`: the quest that moved on at that moment, 0 = none (a talk only). A guest's word
// is passed on by the host to every other guest. Not kept for later joiners.
struct QuestReward {
    PlayerId      player = kNoPlayer;
    std::uint32_t item = 0;   // the item's record (caps are an item too)
    std::uint32_t count = 0;
    std::uint32_t quest = 0;
    bool          operator==(const QuestReward&) const = default;
};
inline constexpr std::uint32_t kMaxRewardCount = 100000;  // more than any one reward hands over
// Records made while playing (ids from FF000000 on) mean nothing in another game.
inline bool validQuestReward(const QuestReward& r) {
    return r.item && r.item < 0xFF000000u && r.count && r.count <= kMaxRewardCount;
}
// Guest -> host: our own loading screen just ended (a door, fast travel). While a game
// loads, what the others did nearby either reached it before the place was loaded (and
// had nothing to work on) or was told once and never again: a container looted, an item
// picked up, a door opened, a car blown up. The host answers with how the world stands
// now: doors, broken things, items taken from the world, who is down and where everyone
// is; and its game tells every container around the players again (Dec 21 test: the host
// looted a container while the guest was loading, and it stayed full for the guest).
struct CatchUp {
    bool operator==(const CatchUp&) const = default;
};

// Settlement building is the party's (Nick, Dec 21: "We also went into settlement mode,
// nothing we did synced up. I scrapped and it was still there for him so he could scrap
// it."). One change a player made in workshop mode: something built (Placed), moved
// (Moved), or scrapped or stored (Removed). Every other game does the same to its own.
//
// Which object: one of the world itself has the same id in every game (`maker` =
// kNoPlayer, `ref` = that id). One built while playing has another id in every game, so
// it is named by the player whose game made it and its id there (`maker`, `ref`); every
// other game keeps which of its own references is its copy of it.
//
// The host is the referee and its world is the truth: it keeps what stands where and what
// is gone, drops a change to something it does not know or that is gone already, and
// tells everything to whoever joins later (`player` = kNoPlayer then). The host's game
// also tells what was built in a settlement before the session; when it has told all of
// one settlement it says so (AllTold, `workshop` = its workbench), and a guest hides what
// only its own save had built there.
enum class BuildChange : std::uint8_t {
    Placed = 1,   // built (or taken out of the workshop's storage) at pos/angle
    Moved,        // now at pos/angle
    Removed,      // scrapped or stored
    AllTold,      // host: everything built at `workshop` before the session has been told
};
// Host -> guests: a random encounter the host's game rolled (a quest the story manager
// started from a random-encounter box), so every guest's game runs the same one, and which
// of the host's references fill its roles, so a guest's own actors of the same roles show
// the host's. Sent when it starts, when the roles change, every few seconds while it runs
// (a guest who was loading hears it too) and once when it is over (`running` false).
struct EncounterRole {
    std::uint32_t alias = 0;   // the role's number in the quest
    std::uint16_t index = 0;   // which of the role's references (a group role holds several)
    std::uint32_t ref = 0;     // the host's reference
    bool          operator==(const EncounterRole&) const = default;
};
inline constexpr std::size_t kMaxEncounterRoles = 160;
struct Encounter {
    std::uint32_t              quest = 0;
    std::uint32_t              trigger = 0;   // the random-encounter box it started from, 0 = not known
    bool                       running = true;
    std::vector<EncounterRole> roles;
    bool                       operator==(const Encounter&) const = default;
};

struct WorkshopChange {
    PlayerId      player = kNoPlayer;   // who did it (the host fills it in for guests)
    BuildChange   what = BuildChange::Placed;
    PlayerId      maker = kNoPlayer;    // whose id `ref` is; kNoPlayer = the world's own id
    std::uint32_t ref = 0;
    std::uint32_t base = 0;             // the record it is an instance of
    Vec3          pos;
    Vec3          angle;                // the game's own (radians around x, y, z)
    std::uint16_t scale = 100;          // percent
    std::uint32_t workshop = 0;         // the settlement's workbench (a reference of the world), 0 = not known
    bool          operator==(const WorkshopChange&) const = default;
};
inline bool validBuildChange(BuildChange c) { return c >= BuildChange::Placed && c <= BuildChange::AllTold; }

// A grenade or mine a player threw or laid (throwables.h in the plugin). The thrower's game
// is the only one that flies it: it says where it is many times a second while it moves
// (Flying, may be lost), where it came to lie (Resting, repeated now and then for a mine),
// and how it ended: Exploded at `pos`, or Gone (picked up again, taken apart). Every other
// game shows a copy at those places and sets off the same explosion at the same spot; what
// that explosion does to enemies is the thrower's game's word, like a bullet's.
enum class ThrowPhase : std::uint8_t {
    Flying = 1,
    Resting,
    Exploded,
    Gone,
};
struct Thrown {
    PlayerId      player = kNoPlayer;  // the thrower (the host fills it in for guests)
    std::uint16_t number = 0;          // the thrower's own count, from 1
    ThrowPhase    phase = ThrowPhase::Flying;
    std::uint32_t weapon = 0;          // the grenade or mine as an item (what the copy looks like)
    std::uint32_t projectile = 0;      // the record of what flies
    std::uint32_t explosion = 0;       // the record of its explosion, 0 = none
    Vec3          pos;
    Vec3          angle;               // the game's own (radians around x, y, z)
    Vec3          vel;                 // units per second, for the receiver's glide
    bool          operator==(const Thrown&) const = default;
};
inline bool validThrowPhase(ThrowPhase p) { return p >= ThrowPhase::Flying && p <= ThrowPhase::Gone; }

// What shows on a player's character besides how it moves: its light (the Pip-Boy light, a
// power armor headlamp, a mining helmet), the chems and food at work in it, and the slowed
// time it is in (Jet). Its own game says so whenever one of them changes; the host fills in
// `player` for guests, passes it on and tells it to whoever joins later.
//  - `light`: on. The others light their stand-in of this player.
//  - `chems`: the records (ALCH) whose effects are running on the character now, sorted.
//    The others' stand-in takes the same, so it resists and looks as its player does.
//  - `slow`: how fast this player's world runs while a chem slows time for it (Jet: well
//    under 1); 1 = not slowed. Time is the party's: every game runs at the slowest player's
//    speed while it lasts, so nobody's game falls behind the others'.
inline constexpr std::size_t kMaxFxChems = 16;
inline constexpr float       kMinSlow = 0.05f;
struct PlayerFx {
    PlayerId                   player = kNoPlayer;
    bool                       light = false;
    float                      slow = 1.0f;
    std::vector<std::uint32_t> chems;
    bool                       operator==(const PlayerFx&) const = default;
};

// The power armor a player's character is in, as its own game has it: told whenever it
// changes; the host fills in `player` for guests, passes it on and tells it to whoever joins
// later.
//  - `inSuit`: the character is in a power armor frame.
//  - `core`: the charge of the fusion core that powers it, in percent (0 = empty: the suit
//    crawls); kNoCore = not known or not in a suit.
//  - `pieces`: the records (ARMO) of the armor pieces still on the frame, sorted. A piece
//    that broke is taken off by the game and is no longer listed: the others take it off
//    their stand-in of this player too.
//  - `jet`: its jetpack is firing right now.
inline constexpr std::size_t  kMaxSuitPieces = 12;
inline constexpr std::uint8_t kNoCore = 255;
struct SuitWear {
    PlayerId                   player = kNoPlayer;
    bool                       inSuit = false;
    bool                       jet = false;
    std::uint8_t               core = kNoCore;
    std::vector<std::uint32_t> pieces;
    bool                       operator==(const SuitWear&) const = default;
};

// Holotapes and notes belong to the whole party, like magazines (Collected): the story they
// tell, the quest they start and the place they mark are for everyone.
//  - Found: a player's character got the holotape (NOTE) or note (BOOK) `item`; `ref` is the
//    world's copy it was picked up from (0 = none: out of a container, handed over by a
//    quest). Every other player gets a copy of their own, and every game switches that world
//    copy off. The host keeps the list (each record once, each world copy once) and tells it
//    to whoever joins later; `player` = kNoPlayer then, and for what a save had before the
//    session.
//  - Read: a player played the holotape or read the note for the first time this session.
//    The host passes it on once per record.
// The host fills in `player` for guests.
enum class PaperWhat : std::uint8_t { Found = 0, Read = 1 };
struct Paper {
    PlayerId      player = kNoPlayer;
    std::uint32_t item = 0;
    std::uint32_t ref = 0;
    PaperWhat     what = PaperWhat::Found;
    bool          operator==(const Paper&) const = default;
};
inline bool validPaper(const Paper& p) { return p.item != 0 && p.what <= PaperWhat::Read; }

// Limbs shot, cut or blown off an actor in one player's game (the head of a raider, the leg
// of a ghoul, the arm of a robot): every other game takes the same limbs off its own, so
// nobody looks at a whole body where the others see a headless one. `actor` is the HOST's
// reference id of it (as KillXp); `limbs` has one bit per body part, numbered as the game
// numbers them (0 torso, 1 head ... see the plugin's gore.h). Limbs only ever come off, so
// the host keeps the sum per actor, passes on only what is news, and tells it to whoever
// joins later or comes out of a loading screen (`player` = kNoPlayer then). The host fills
// in `player` for guests.
struct LimbsOff {
    PlayerId      player = kNoPlayer;
    std::uint32_t actor = 0;
    std::uint32_t limbs = 0;
    bool          operator==(const LimbsOff&) const = default;
};
inline constexpr std::uint32_t kLimbBits = (1u << 26) - 1;  // the game has 26 body parts

// Host -> guests: the host's legendary enemy `actor` (the host's reference id) mutated: it
// healed and got stronger. Which enemy is legendary is the host's word already (NpcSpawn
// names the record each of its actors is made from); when one mutates is the host's word
// too, since every game would otherwise roll that on its own copy. `spell` is the record of
// what it cast on itself (0 = not known). Kept for whoever joins later.
struct Mutation {
    std::uint32_t actor = 0;
    std::uint32_t spell = 0;
    bool          operator==(const Mutation&) const = default;
};
// A party vote before a story choice that cannot be undone (siding with one faction against
// another). A player's game holds the quest stage that commits the choice and asks; the
// host opens the vote, counts and closes it (see wp/vote.h): most votes win, the host
// breaks a tie, and whoever has not answered when the time is up is not counted.
//   Ask    guest -> host   `player` wants (`quest`, `stage`) to happen.
//   Open   host -> all     vote `id` is open for `seconds`; `player` asked.
//   Cast   player -> host -> all   `player` answered `value` (1 yes, 0 no); host adds the count.
//   Closed host -> all     `value` 1 = the party said yes (the asker's game lets the stage
//                          through), 0 = no; `tie`: the host's vote decided.
enum class VoteStep : std::uint8_t { Ask = 1, Open, Cast, Closed };
struct PartyVote {
    PlayerId      player = kNoPlayer;
    VoteStep      step = VoteStep::Ask;
    std::uint32_t id = 0;          // the vote's number (the host's; 0 in Ask)
    std::uint32_t quest = 0;       // the quest's record
    std::uint16_t stage = 0;
    std::uint8_t  value = 0;
    std::uint8_t  yes = 0, no = 0; // the count so far (Open, Cast, Closed)
    std::uint16_t seconds = 0;     // Open: how long the vote stays open from now
    bool          tie = false;
    bool          operator==(const PartyVote&) const = default;
};
inline bool validVoteStep(VoteStep s) { return s >= VoteStep::Ask && s <= VoteStep::Closed; }

// Host -> guests: which co-op game this is, and "the host's game was just saved". A co-op
// game ("campaign") is the host's playthrough: the number is made the first time a save
// hosts and stays with every save that follows from it, so a guest's game can tell whether
// the save it has loaded has played with this host before. Sent to everyone who joins
// (`saved` false) and each time the host's game writes a save (`saved` true): the guests'
// games save then too, so the host's world and every guest's character are from the same
// moment.
struct CampaignMark {
    std::uint64_t campaign = 0;    // never 0 on the wire
    std::uint32_t serial = 0;      // counts the host's saves this session
    bool          saved = false;
    std::string   hostName;        // for the guest's messages and save names (max 32 bytes)
    bool          operator==(const CampaignMark&) const = default;
};

// Putting right what drifted apart (see wp/drift.h). Every few seconds a guest's game tells
// the host how a handful of things around its character stand in its own game: is this door
// open, this lock locked, this barrel burnt, this item still lying there, this enemy alive,
// how far is this quest (StateCheck). The host compares each with its own game, or with what
// the session remembers where its game has not loaded the thing, and answers with the ones
// that stood differently twice in a row (StateFix): the guest's game then does to its own
// what the host's says, the same way it does when the change is told the first time.
enum class StateKind : std::uint8_t {
    Door = 1,       // value: 1 open, 0 closed
    Lock,           // value: 1 locked, 0 unlocked
    Destruction,    // value: the destruction stage (only ever put right upwards)
    Item,           // value: 1 lying in the world, 0 gone (only ever put right to gone)
    Actor,          // value: 1 alive, 0 dead
    QuestStage,     // value: the quest's current stage (only ever put right upwards)
    QuestDone,      // value: 1 the quest is completed (only ever put right to completed)
};
inline bool validStateKind(StateKind k) { return k >= StateKind::Door && k <= StateKind::QuestDone; }
struct StateEntry {
    StateKind     kind = StateKind::Door;
    std::uint32_t ref = 0;      // the reference (or the quest's record): an id from the game's files
    std::uint16_t value = 0;
    bool          operator==(const StateEntry&) const = default;
};
inline constexpr std::size_t kMaxStateEntries = 128;
// Guest -> host.
struct StateCheck {
    std::vector<StateEntry> entries;
    bool                    operator==(const StateCheck&) const = default;
};
// Host -> that guest: `value` is how each stands in the host's game.
struct StateFix {
    std::vector<StateEntry> entries;
    bool                    operator==(const StateFix&) const = default;
};

// A trade between two players, step by step. Every message goes through the host, which
// keeps the one table of open trades (wp/trade.h) and is the only one to say Done.
//  Ask       `from` wants to trade with `to`.
//  Agree     `from` (the one asked) says yes: the window opens on both PCs.
//  Offer     everything `from` now puts on the table (`items`), numbered by `revision`
//            (counting up). A changed offer takes back both players' "ready".
//  Ready     `from` accepts: its own offer is `revision`, the other's offer it looked at
//            is `seen`. Only counts when both numbers are the newest.
//  NotReady  `from` takes its "ready" back.
//  Cancel    `from` closes the trade (also sent by the host: the other player is busy,
//            left, or the trade is unknown).
//  Done      from the host only, one to each of the two: `items` is what `to` receives,
//            `gives` is what `to` hands over. Each game then moves the items in its own
//            player's inventory.
enum class TradeStep : std::uint8_t { Ask = 1, Agree, Offer, Ready, NotReady, Cancel, Done };
inline bool validTradeStep(TradeStep s) { return s >= TradeStep::Ask && s <= TradeStep::Done; }
inline constexpr std::size_t kMaxTradeItems = 200;  // kinds of items in one offer
struct Trade {
    PlayerId      from = kNoPlayer;   // the host fills it in for guests
    PlayerId      to = kNoPlayer;
    TradeStep     step = TradeStep::Ask;
    std::uint16_t revision = 0;
    std::uint16_t seen = 0;
    std::vector<ContainerItem> items;
    std::vector<ContainerItem> gives;
    bool          operator==(const Trade&) const = default;
};

// A mark one player sets for the party: a spot in the world, an enemy or another actor,
// or a thing (a container, a door, an item on the ground). Shown on every other player's
// screen for a while. `ref` is the HOST's id of the actor or thing (0 for a spot); `pos`
// is where it was when marked, `area` the interior cell or worldspace (as in PlayerArea).
// Clear takes the player's own marks away.
enum class PingKind : std::uint8_t { Clear = 0, Spot, Enemy, Friend, Thing };
inline bool validPingKind(PingKind k) { return k <= PingKind::Thing; }
struct PartyPing {
    PlayerId      player = kNoPlayer;  // who marked it (the host fills it in for guests)
    PingKind      kind = PingKind::Spot;
    std::uint32_t ref = 0;
    std::uint32_t area = 0;
    Vec3          pos;
    bool          operator==(const PartyPing&) const = default;
};

// Keeping a session alive when its host leaves.
//
// Host -> all: who takes the session over if the host goes (`heir`, kNoPlayer = nobody) and
// where the others find that player then ("steam:<id>" or "ip:port"). Sent whenever it changes.
struct Succession {
    PlayerId    heir = kNoPlayer;
    std::string address;
    bool        operator==(const Succession&) const = default;
};
// Host -> heir: what the host keeps for whoever joins later (containers, quests, doors, what
// was built ...) and the seats of every player, in parts. `backup` numbers the copy; a copy
// counts once all `parts` of it are here. Sent every so often and once more when the host leaves.
inline constexpr std::size_t kHandoverPartBytes = 4000;
inline constexpr std::size_t kMaxHandoverParts = 4000;   // 16 MB
struct HandoverState {
    std::uint32_t             backup = 0;
    std::uint16_t             part = 0;
    std::uint16_t             parts = 0;
    std::vector<std::uint8_t> bytes;
    bool                      operator==(const HandoverState&) const = default;
};
// Host -> all: the host is leaving now. `heir` hosts the session from here on; everyone else
// connects to `address` and says which seat is theirs. kNoPlayer = nobody can take over: the
// session ends.
struct HostHandover {
    PlayerId    heir = kNoPlayer;
    std::string address;
    bool        operator==(const HostHandover&) const = default;
};

// Allies: creatures a player calmed or turned on their own kind, the host's companions, and
// who can die (allies.h). `actor` is the reference in the host's game (an actor the host's
// game created has another id on a guest; the plugin translates).
//  - Effect: `player`'s character put the spell `a` (its effect record `b`) on the actor
//    (value 1: Wasteland Whisperer, Animal Friend, Intimidation, a robot incited), or that
//    spell ended on it early (value 0). Every other game puts the same spell on its own, cast
//    by that player's stand-in, so the host's game (which runs the actor) calms it too.
//  - Follow: from a guest, a wish: the host's companion `actor` should follow me (value 1) or
//    go back to the host (value 0); only the host hears it. From the host, how it stands: the
//    companion follows player `a` (value 1) or the host again (value 0). Kept for who joins.
//  - Standing: only from the host: its actor can't die (value 2, "essential"), can only be
//    killed by a player (1, "protected") or is mortal (0). A guest's copy is made the same,
//    so nobody kills in their own game someone who can't die in the host's. Kept for who joins.
//  - Inventory: from a guest (value 0, no items), a wish to look into the host's companion
//    `actor`; only the host hears it. From the host (value 1): what that companion carries,
//    for player `a`, whose game makes its copy carry the same and opens it.
enum class AllyKind : std::uint8_t { Effect = 1, Follow = 2, Standing = 3, Inventory = 4 };
struct AllyItem {
    std::uint32_t item = 0;
    std::int32_t  count = 0;
    bool          operator==(const AllyItem&) const = default;
};
inline constexpr std::size_t kMaxAllyItems = 400;
struct AllyEvent {
    PlayerId              player = kNoPlayer;  // whose game says so (the host fills it in for guests); kNoPlayer: from before
    AllyKind              kind = AllyKind::Effect;
    std::uint32_t         actor = 0;
    std::uint32_t         a = 0;
    std::uint32_t         b = 0;
    std::uint8_t          value = 0;
    std::vector<AllyItem> items;               // Inventory answers only
    bool                  operator==(const AllyEvent&) const = default;
};
inline bool validAllyEvent(const AllyEvent& e) {
    if (!e.actor || e.kind < AllyKind::Effect || e.kind > AllyKind::Inventory) return false;
    if (e.items.size() > kMaxAllyItems) return false;
    switch (e.kind) {
        case AllyKind::Effect: return e.a != 0 && e.value <= 1 && e.items.empty();
        case AllyKind::Follow: return e.value <= 1 && e.items.empty();
        case AllyKind::Standing: return e.value <= 2 && e.items.empty();
        case AllyKind::Inventory: return e.value <= 1 && (e.value == 1 || e.items.empty());
    }
    return false;
}

// Host -> guests: how the host's game holds its encounter zones (the game's ECZN records: a
// dungeon, a town, a stretch of the wasteland). A zone decides two things every game would
// otherwise decide for itself:
//  - `level`: the level the zone was locked at when its player first came in. Enemies made
//    from "one of these by level" lists and the loot rolled there are picked for that level,
//    so two games with players of different levels fill the same place with different
//    enemies. 0 = the host has not been there: then `hostLevel` (the host character's level)
//    is what the zone would lock at in the host's game, within the zone's own limits.
//  - `detach`, `attach`, `reset`: the game hours (counted as the game counts them, since its
//    start) when the host's game last left the zone, last entered it, and when it is due to
//    refill. A cleared place refills by these clocks, and each save has its own.
// A guest writes all of it into its own records, so its game picks for the host's level and
// refills when the host's does. The host tells every zone on joining and each one again when
// it changes. `hours`: the host's game hours when this was read (for the log).
struct ZoneInfo {
    std::uint32_t zone = 0;
    std::uint16_t level = 0;
    std::uint32_t detach = 0, attach = 0, reset = 0;
    bool          operator==(const ZoneInfo&) const = default;
};
inline constexpr std::size_t kMaxZonesPerMessage = 200;
struct ZoneStates {
    std::uint16_t         hostLevel = 0;
    std::uint32_t         hours = 0;
    std::vector<ZoneInfo> zones;
    bool                  operator==(const ZoneStates&) const = default;
};

// Host -> guests: which places (the game's LCTN records) count as cleared in the host's
// game. The map says "Cleared" by it, and a cleared place takes longer to refill. Told in
// full on joining (only the cleared ones) and one by one when it changes.
struct PlaceState {
    std::uint32_t location = 0;
    bool          cleared = false;
    bool          operator==(const PlaceState&) const = default;
};
inline constexpr std::size_t kMaxPlacesPerMessage = 250;
struct PlaceStates {
    std::vector<PlaceState> places;
    bool                    operator==(const PlaceStates&) const = default;
};

// Whoever runs an actor -> the others: everything a LIVING actor of its world carries (not
// only what it wears, which is NpcGear): the caps, ammo, chems and junk each game rolls for
// itself when it makes a leveled enemy. A guest makes its own copy carry the same, so a
// pickpocket finds the same things and the body holds the right loot the moment it falls.
// `actor` is the reference id in the teller's game (the host's id, as ContainerContents
// names a body). Told once per actor and again when it changes.
struct NpcLoot {
    std::uint32_t              actor = 0;
    std::vector<ContainerItem> items;
    bool                       operator==(const NpcLoot&) const = default;
};

// An actor of the world itself died (or, `dead` false, lives again after its place
// refilled) in one player's game where no other game was looking: a guest who ran off and
// cleared a building alone, the host fighting while a guest was elsewhere. The host keeps
// the list for the session and tells it to everyone, also to who joins later, and every
// game kills its own copy of that reference when it loads it: nobody walks into a room
// another player has emptied and finds it full. `player`: whose game saw it (the host fills
// it in); `party`: a player killed it.
struct ActorFate {
    PlayerId      player = kNoPlayer;
    std::uint32_t actor = 0;
    bool          dead = true;
    bool          party = false;
    bool          operator==(const ActorFate&) const = default;
};

// Host -> all: whose game runs the NPCs around each player. Players who stand together (the
// same area, within loading range of each other) share one world: the host's game runs it
// when the host is among them, else the game of the one who has been in the session
// longest (the lowest player number). That player is the group's steward: its game's NPCs
// are the ones the others in the group see, as the host's are everywhere else.
struct Steward {
    PlayerId player = kNoPlayer;
    PlayerId steward = kHostPlayer;
    bool     operator==(const Steward&) const = default;
};
struct Stewards {
    std::vector<Steward> who;
    bool                 operator==(const Stewards&) const = default;
};

// Guest -> host: "I am the steward here and my game runs this actor, which nobody else has
// announced": the host gives it a net id (NpcSpawn) owned by that guest (OwnershipChange),
// and the guest's snapshots and animation events for it are passed to the others like the
// host's own. Refused without a word when the guest is not a steward or the host's game
// has the actor itself. The guest ends it with NpcGone.
struct NpcClaim {
    std::uint32_t refForm = 0;
    std::uint32_t baseForm = 0;
    bool          operator==(const NpcClaim&) const = default;
};

// Something that goes on burning, leaking or glowing where it was made: the fire a molotov
// leaves, burning oil, a cloud of gas, a puddle of radiation from a weapon. The game that
// saw it appear says so; every other game that has nothing of the kind at that place puts
// the same one there, and each game then lets it burn out by its own clock. `base` is the
// hazard's record, `number` counts up per sender (0 is never sent), `area` is the place
// it is in as PlayerArea names places (0 = outdoors). The host fills in `player` for
// guests and passes it on. Not kept for late joiners: these last seconds.
struct HazardSpawn {
    PlayerId      player = kNoPlayer;
    std::uint16_t number = 0;
    std::uint32_t base = 0;
    std::uint32_t area = 0;
    Vec3          pos;
    float         radius = 0.0f;    // units, as the sender's game has it (0 = the record's own)
    float         lifetime = 0.0f;  // seconds it still has to go there (0 = the record's own)
    bool          operator==(const HazardSpawn&) const = default;
};
inline bool validHazard(const HazardSpawn& h) {
    const auto ok = [](float v) { return v == v && v > -1.0e7f && v < 1.0e7f; };
    return h.number && h.base && ok(h.pos.x) && ok(h.pos.y) && ok(h.pos.z) && ok(h.radius) && ok(h.lifetime) &&
           h.radius >= 0.0f && h.lifetime >= 0.0f;
}

// How a player's own character is: crippled limbs, radiation, addictions and illnesses,
// and the perks of it that change what others' games work out for it. Its own game says so
// whenever one of them changes; the host fills in `player` for guests, passes it on and
// tells it to whoever joins later.
//  - `crippled`: one bit per limb (kLimb...). The others' stand-in of this player gets the
//    same limbs crippled (it limps), and the nameplate over it names them.
//  - `rads`: radiation points, 0 to 1000 (the red part of its health bar).
//  - `addictions`, `illnesses`: the records (SPEL of the addiction kind; the survival
//    illnesses' ALCH) at work in the character, sorted. Shown on its nameplate.
//  - `perks`: the perk records (PERK) it holds out of the short list that matters to other
//    games (taking less damage, Ricochet, sneaking), sorted. The host gives its stand-in of
//    this player the same, because the host's game works out what its enemies do to it.
inline constexpr std::uint8_t kLimbHead = 1u << 0, kLimbTorso = 1u << 1, kLimbLeftArm = 1u << 2, kLimbRightArm = 1u << 3,
                              kLimbLeftLeg = 1u << 4, kLimbRightLeg = 1u << 5, kLimbAll = 0x3F;
inline constexpr std::size_t   kMaxStatusForms = 12;
inline constexpr std::size_t   kMaxStatusPerks = 48;
inline constexpr std::uint16_t kMaxRads = 1000;
struct PlayerStatus {
    PlayerId                   player = kNoPlayer;
    std::uint8_t               crippled = 0;
    std::uint16_t              rads = 0;
    std::vector<std::uint32_t> addictions;
    std::vector<std::uint32_t> illnesses;
    std::vector<std::uint32_t> perks;
    bool                       operator==(const PlayerStatus&) const = default;
};

// Something that happened to a player's character, or that it did, in its own game and
// that the others should see too. Not kept: whoever joins later has missed it. The host
// fills in `player` for guests and passes it on.
//  - Stagger: it was staggered. `dir.x` is the direction (the game's own 0 to 1 turn) and
//    `amount` how hard (0 to 1); the others' stand-in staggers the same way.
//  - Knockdown: it was knocked off its feet (a Super Mutant's hit, a blast); the stand-in
//    falls limp. `dir` is the way it was thrown, `amount` how hard.
//  - GetUp: it is getting up again.
//  - Perk: a perk of its went off. `form` is the perk record; `target` the HOST's id of the
//    actor it went off on (0 = none), `pos` where.
//  - WeaponHit: its hit set something off: `form` is the explosion record that went off
//    at `pos` (0 = none: an explosive bullet, a missile), `extra` the records (ENCH, SPEL)
//    whose effects its hit put on `target` (the HOST's id; burning, frozen, bleeding ...).
enum class CombatFxKind : std::uint8_t { Stagger = 1, Knockdown, GetUp, Perk, WeaponHit };
inline constexpr std::size_t kMaxCombatFxExtra = 4;
struct CombatFx {
    PlayerId                   player = kNoPlayer;
    CombatFxKind               kind = CombatFxKind::Stagger;
    std::uint32_t              form = 0;
    std::uint32_t              target = 0;
    Vec3                       pos;
    Vec3                       dir;
    float                      amount = 0.0f;
    std::vector<std::uint32_t> extra;
    bool                       operator==(const CombatFx&) const = default;
};
// The same status as it may be passed on as `player`'s: lists no longer than the wire
// carries, numbers in bounds.
PlayerStatus tidyStatus(PlayerStatus status, PlayerId player);
// Whether it says anything at all (the kind is known, the numbers are numbers).
bool validCombatFx(const CombatFx& fx);

using Message = std::variant<Hello, Welcome, Reject, PlayerJoined, PlayerLeft, Heartbeat, ActorSnapshot,
                             OwnershipChange, InteractRequest, InteractResult, HitEvent, Chat, Appearance,
                             Equipment, Ping, Pong, AnimEvent, NpcSpawn, NpcGone, SnapshotBatch, ObjectMoves,
                             ObjectRest, ObjectGone, Shots, WorldState, PlayerLife, StimpakRequest,
                             StimpakUsed, RespawnRequest, PartyRespawn, PlayerArea, ContainerChange,
                             ContainerContents, Collected, OpenState, TriggerEnter, Destruction, QuestProgress,
                             RadioLine, KillXp, CatchUp, NpcGear, WorkshopChange, Thrown, QuestReward, LockState, Encounter, FactionState,
                             StoryEvent, WorldSwitch, SettlementFact, PlayerFx, LimbsOff, Mutation, TimeSkip, MapMarkers,
                             CampaignMark,
                             StateCheck, StateFix,
                             Trade, PartyPing,
                             Succession, HandoverState, HostHandover,
                             PartyScaling,
                             PartyVote,
                             AllyEvent,
                             ZoneStates, PlaceStates, NpcLoot, ActorFate, Stewards, NpcClaim,
                             HazardSpawn,
                             SuitWear, Paper,
                             PlayerStatus, CombatFx>;

std::vector<std::uint8_t> encode(const Message& msg);
// Returns nullopt for unknown types, truncated or malformed packets.
std::optional<Message> decode(const std::vector<std::uint8_t>& bytes);

// Whether a message must arrive (reliable, ordered) or may be dropped.
bool isReliable(const Message& msg);

}  // namespace wp
