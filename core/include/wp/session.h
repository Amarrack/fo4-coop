#pragma once
// Session layer: join handshake, player slots, ownership enforcement, relaying.
// The host runs HostSession inside its own game; guests run ClientSession.
// Neither knows about Fallout 4: the plugin's Game Adapter plugs in via callbacks.
#include <array>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <tuple>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "wp/diagnostics.h"
#include "wp/drift.h"
#include "wp/entity_registry.h"
#include "wp/interpolation.h"
#include "wp/load_order.h"
#include "wp/messages.h"
#include "wp/trade.h"
#include "wp/stewards.h"
#include "wp/transport.h"
#include "wp/vote.h"

namespace wp {

// The same quest change heard again this soon is an echo (each game's copy of a chain of
// stages reports it), not news.
inline constexpr Tick kQuestRepeatTicks = kTickRate * 10;
inline constexpr std::size_t kMaxQuestRecord = 5000;

struct SessionConfig {
    std::string   gameVersion = "1.11.240";
    std::string   modVersion = "0.1.0";
    std::uint64_t loadOrderHash = 0;
    // Our game's plugins (load_order.h). The host sends its list to every guest, which
    // matches record ids by plugin name; which DLC are loaded is read from it. Empty =
    // not known: nothing is matched or checked.
    LoadOrder     loadOrder;
    // Host only: who may join when the DLC differ.
    DlcRule       dlcRule = DlcRule::Same;
    std::string   playerName = "Host";
    // Host only: the difficulty every guest is forced onto (see Welcome::difficulty).
    std::uint8_t  difficulty = kDifficultyNormal;
    Tick          heartbeatEvery = kTickRate;        // 1 s
    // Host only: how long a party vote stays open (see wp/vote.h).
    Tick          voteLimit = kTickRate * 60;
    Tick          timeoutAfter = kTickRate * 10;     // 10 s of silence drops a player
    // Guest: how long the host may take to answer our Hello (a Steam relay link can need
    // several seconds to open) before connecting counts as failed.
    Tick          connectTimeout = kTickRate * 20;
    // Round-trip and loss measurement: a Ping to every link this often.
    std::uint32_t pingEveryMs = 1000;
    // publishMany: how many of an actor's earlier states travel again with each new one
    // (0..3), so a lost packet loses nothing.
    int           snapshotRepeat = 1;
    // sendAnimEvent: how many unreliable copies follow the reliable one at once and on the
    // next ticks (0..3).
    int           eventRepeat = 2;
    // Wall clock in milliseconds for round trips; unset = steady clock. Tests pass their own.
    std::function<std::uint32_t()> clockMs;
    // Host only. Sleeping and waiting (see TimeSkip): true = the time passes once every
    // player has slept or waited inside `timeSkipWindowMs`; false = one player is enough.
    bool          timeSkipNeedsAll = true;
    std::uint32_t timeSkipWindowMs = 120000;

    // --- Coming back into a session, and a session that outlives its host ---
    // Guest: the session we were in last and our seat in it (kept on disk by the plugin, so
    // it survives a crash), sent with Hello. A host that runs that session gives us our old
    // player id back. All 0 / kNoPlayer = none.
    std::uint64_t rejoinSession = 0;
    std::uint64_t rejoinKey = 0;
    PlayerId      rejoinWas = kNoPlayer;
    // Guest: when the connection to the host is lost during the session, keep trying to get
    // back in for this long (0 = don't: the session just ends, as it used to), one try
    // every `rejoinEvery`, each given `rejoinAttempt` to be answered.
    Tick          rejoinFor = kTickRate * 120;
    Tick          rejoinEvery = kTickRate * 2;
    Tick          rejoinAttempt = kTickRate * 8;
    // Guest: the UDP port our game listens on if the session is handed to us (0 = we can't
    // host over direct IP; over Steam it isn't needed).
    std::uint16_t listenPort = 0;
    // Host: name a guest who takes the session over when we leave or vanish, and send that
    // guest a copy of what we keep every `backupEvery` (when it changed).
    // Guest: take the session over when we are named and the host says goodbye, or has
    // been unreachable for `takeoverAfter`.
    bool          handover = true;
    Tick          backupEvery = kTickRate * 10;
    Tick          takeoverAfter = kTickRate * 15;
    // Host: the session's number; 0 = make one up at start. Tests pass their own.
    std::uint64_t sessionId = 0;
};

// A place in a session: who we were in it. A guest sends it back to be the same player again.
struct SessionTicket {
    std::uint64_t session = 0;
    std::uint64_t key = 0;
    PlayerId      id = kNoPlayer;
    bool          valid() const { return session != 0 && key != 0 && id != kNoPlayer; }
    bool          operator==(const SessionTicket&) const = default;
};

// What a guest starts hosting from when the session is handed to it (see
// ClientSession::takeover and HostSession::adopt).
struct Takeover {
    std::uint64_t             session = 0;
    PlayerId                  self = kHostPlayer;   // the id we had as a guest, and keep
    PlayerId                  oldHost = kHostPlayer;
    std::uint8_t              difficulty = kDifficultyNormal;  // the session's, as the old host set it
    bool                      goodbye = false;      // the old host said it was leaving (else: it vanished)
    std::vector<std::uint8_t> state;                // the old host's last copy of what it keeps; may be empty
    // What we had told the old host about our own character.
    std::uint32_t             area = 0;
    bool                      down = false;
    std::optional<PlayerFx>   fx;
    std::optional<Appearance> look;
    std::optional<Equipment>  gear;
};

struct SessionCallbacks {
    std::function<void(const PlayerInfo&, NetId avatar)> onPlayerJoined;
    std::function<void(PlayerId)>                        onPlayerLeft;
    std::function<void(const ActorState&)>               onActorState;
    std::function<void(NetId, PlayerId)>                 onOwnershipChange;
    // Host: should this interaction succeed? (e.g. is the item still there?)
    // Unset = the session's own door/pickup bookkeeping decides.
    std::function<bool(const InteractRequest&, PlayerId)> validateInteract;
    std::function<void(const InteractResult&)>           onInteractResult;
    // Called on the machine that owns the target. Apply damage there.
    std::function<void(const HitEvent&)>                 onHit;
    std::function<void(const Chat&)>                     onChat;
    // An animation event of an actor someone else owns: replay it on the stand-in.
    std::function<void(const AnimEvent&)>                onAnimEvent;
    // Guest: the host started / stopped sending one of its world's actors.
    std::function<void(const NpcSpawn&)>                 onNpcSpawn;
    std::function<void(NetId)>                           onNpcGone;
    // Loose objects another player's game is moving (`rest`: where they came to rest),
    // and one that is gone from its owner's world.
    std::function<void(const std::vector<ObjectState>&, bool rest)> onObjects;
    std::function<void(const ObjectGone&)>               onObjectGone;
    // Another player put something into a container of the world or took it out.
    std::function<void(const ContainerChange&)>          onContainer;
    // Everything a container holds in another player's game: the host's (the truth for a
    // guest), or a guest's where the host's game has not loaded the container.
    std::function<void(const ContainerContents&)>        onContents;
    // A magazine or bobblehead another player collected (or, on joining, one the party had
    // already): give our own character what it gives. Each record is told once.
    std::function<void(const Collected&)>                onCollected;
    // Another player opened or closed a door, a fridge, a box lid... (see OpenState).
    std::function<void(const OpenState&)>                onOpenState;
    // Sleeping and waiting (see TimeSkip). On the host too, for its own and its guests':
    // at Passed the host's game moves its clock forward by `hours`.
    std::function<void(const TimeSkip&)>                 onTimeSkip;
    // Places another player's game has on its map that the party did not have yet.
    std::function<void(const MapMarkers&)>               onMapMarkers;
    // A party vote opened, got an answer or closed (see PartyVote). The host's own game
    // hears every step too, its own included.
    std::function<void(const PartyVote&)>                onVote;
    // A lock was opened or locked again in another player's game (see LockState).
    std::function<void(const LockState&)>                onLockState;
    // Guest: the host's enemy scaling rules, on joining and whenever they change.
    std::function<void(const PartyScaling&)>             onPartyScaling;
    // A bounty or a faction's stance changed in another player's game (see FactionState).
    std::function<void(const FactionState&)>             onFactionState;
    // Another player talks to an NPC, a talk changed one of the game's global variables,
    // the host's game plays a scripted scene, something was made at a crafting station
    // (see StoryEvent).
    std::function<void(const StoryEvent&)>               onStory;
    // Something was switched in another player's game: a trap, a mine, a switch, a turret,
    // a fixture (see WorldSwitch).
    std::function<void(const WorldSwitch&)>              onWorldSwitch;
    // Something that is so in a settlement or about a companion (see SettlementFact). On the
    // host: a guest's wire or switch, or a guest asking for a settler's job.
    std::function<void(const SettlementFact&)>           onFact;
    // Another player's light, chems or slowed time changed (or, on joining, how they stand).
    std::function<void(const PlayerFx&)>                 onPlayerFx;
    // Another player's power armor changed: fusion core charge, pieces on it, jetpack (or,
    // on joining, how it stands). See SuitWear.
    std::function<void(const SuitWear&)>                 onSuitWear;
    // Another player found a holotape or a note, or played or read one (or, on joining, what
    // the party has already). See Paper.
    std::function<void(const Paper&)>                    onPaper;
    // Another player's crippled limbs, radiation, addictions, illnesses or perks changed (or,
    // on joining, how they stand): see PlayerStatus.
    std::function<void(const PlayerStatus&)>             onPlayerStatus;
    // Another player was staggered or knocked down, a perk of its went off, or its hit set
    // something off (see CombatFx).
    std::function<void(const CombatFx&)>                 onCombatFx;
    // Limbs came off an actor in another player's game (or had, before we joined): only the
    // limbs that are news to us are named.
    std::function<void(const LimbsOff&)>                 onLimbsOff;
    // A creature calmed, a companion's follow or inventory, who can't die (see AllyEvent).
    // On the host also a guest's wishes (Follow, Inventory with value 0).
    std::function<void(const AllyEvent&)>                onAllyEvent;
    // Guest: the host's legendary enemy mutated (see Mutation).
    std::function<void(const Mutation&)>                 onMutation;
    // Guest: how the host's game holds its encounter zones (see ZoneStates), and which
    // places count as cleared there (PlaceStates).
    std::function<void(const ZoneStates&)>               onZones;
    std::function<void(const PlaceStates&)>              onPlaces;
    // What a living actor carries in the game that runs it (see NpcLoot).
    std::function<void(const NpcLoot&)>                  onNpcLoot;
    // An actor died (or lives again) where another game was looking (see ActorFate); on
    // joining and after a loading screen, every death the host has on its list.
    std::function<void(const ActorFate&)>                onFate;
    // Whose game runs the NPCs around each player changed (see Stewards).
    std::function<void(const Stewards&)>                 onStewards;
    // A quest moved on in another player's game (or, on joining, earlier this session:
    // `late`): our game does the same to its own copy (see QuestProgress).
    std::function<void(const QuestProgress&)>            onQuest;
    // Guest: a radio line started in the host's game; ours plays the same, in step (see
    // RadioLine).
    std::function<void(const RadioLine&)>                onRadio;
    // Another player's game paid kill XP for an actor: ours pays the same unless it already
    // did (see KillXp).
    std::function<void(const KillXp&)>                   onKillXp;
    // Another player was handed a reward in a talk or by a quest: our game gives our own
    // player the same unless it already did (see QuestReward).
    std::function<void(const QuestReward&)>              onQuestReward;
    // Guest: what one of the host's actors wears and holds (NpcGear).
    std::function<void(const NpcGear&)>                  onNpcGear;
    // Guest: which co-op game this is, or that the host's game was just saved (CampaignMark).
    std::function<void(const CampaignMark&)>             onCampaign;
    // Guest: a random encounter the host's game runs, and who fills its roles (Encounter).
    std::function<void(const Encounter&)>                onEncounter;
    // Host: a guest's character walked into a trigger box of the world; the host's game
    // is to run it. Guest: the host's game ran a trigger box; ours runs it too (see
    // TriggerEnter in messages.h).
    std::function<void(const TriggerEnter&)>             onTrigger;
    // Something breakable reached a destruction stage in another player's game (see
    // Destruction): a barrel caught fire, blew up...
    std::function<void(const Destruction&)>              onDestruction;
    // Another player built, moved, scrapped or stored something in a settlement, or it
    // stood so before we joined (see WorkshopChange).
    std::function<void(const WorkshopChange&)>           onWorkshop;
    // A step of a trade with us (see Trade): asked, agreed, the other's offer, ready, cancelled, done.
    std::function<void(const Trade&)>                    onTrade;
    // Another player marked a spot, an enemy or a thing for the party (see PartyPing).
    std::function<void(const PartyPing&)>                onPartyPing;
    // A grenade or mine another player threw: where it is, where it lies, how it ended.
    std::function<void(const Thrown&)>                   onThrown;
    // Another player's game saw a fire, a gas cloud or the like appear (see HazardSpawn).
    std::function<void(const HazardSpawn&)>              onHazard;
    // Shots other players' games (and, on a guest, the host's NPCs) fired and where they
    // landed; each one is delivered once.
    std::function<void(const std::vector<Shot>&, const std::vector<ShotImpact>&)> onShots;
    std::function<void(const WorldState&)>               onWorld;      // guest only: the host's sky and clock
    // Dying in co-op (see PlayerLife in messages.h). Another player went down, or is up
    // again without a stimpak.
    std::function<void(const PlayerLife&)>               onLife;
    // A stimpak was used on a player. Everyone hears it: `by` pays, `target` is healed
    // or gets up.
    std::function<void(const StimpakUsed&)>              onStimpak;
    // Host: every player is down (called once per wipe). Answer with respawn(kNoPlayer, place).
    std::function<void()>                                onWipe;
    // Host: a guest who is down gives up waiting. Answer with respawn(player, place).
    std::function<void(PlayerId)>                        onGiveUp;
    // Another player's character is in this area of the world now (see PlayerArea).
    std::function<void(const PlayerArea&)>               onArea;
    // Guest: the host sends one player or everyone to a place.
    std::function<void(const PartyRespawn&)>             onRespawn;
    // Host: a guest's loading screen ended and it asked how the world stands (CatchUp). The
    // session has told it again what it keeps (doors, broken things, items taken from the
    // world...); the host's game is to tell every container around the players again.
    std::function<void(PlayerId)>                        onCatchUp;
    // Putting right what drifted apart (wp/drift.h). Host: a guest told how some things stand
    // in its game; the host's game is to say how the same things stand there and hand both
    // to answerStateCheck (unset: the session answers at once from what it remembers).
    // Guest: the host's answer; our game does to its own what each entry says.
    std::function<void(PlayerId, const StateCheck&)>     onStateCheck;
    std::function<void(const StateFix&)>                 onStateFix;
    // Guest: the connection to the host is gone and we are trying to get back in (`lost`),
    // or we are back in (`lost` false; `moved`: with another player as host now).
    std::function<void(bool lost, bool moved)>           onLink;
    // Host: who would take the session over changed (kNoPlayer = nobody).
    std::function<void(PlayerId heir)>                   onHeir;
    std::function<void(const Reject&)>                   onRejected;   // guest only
    // Host: someone asked to join and was turned away (`name` is what they call themselves).
    std::function<void(const std::string& name, const Reject&)> onRefused;
    // Diagnostics: what the session decides and why, and every packet (for tracing).
    std::function<void(LogLevel, const std::string&)>    onLog;
    std::function<void(const PacketTrace&)>              onPacket;
};

// Animation events: numbering of what we send, unreliable copies still owed, and the
// numbers already seen per actor (to drop copies).
class EventRepeater {
public:
    // Numbers `ev` and returns it; `copies` more are owed on the following ticks.
    AnimEvent stamp(AnimEvent ev, Tick now, int copies);
    // The unreliable copies due now (each call returns every pending event once).
    std::vector<AnimEvent> due();
    // False when this event of this actor was seen before.
    bool firstTime(const AnimEvent& ev);
    void forget(NetId actor);

private:
    struct Seen {
        std::array<std::uint16_t, 32> seqs{};
        std::size_t                   next = 0, count = 0;
    };
    std::unordered_map<NetId, std::uint16_t> nextSeq_;
    std::unordered_map<NetId, Seen>          seen_;
    std::vector<std::pair<AnimEvent, int>>   owed_;
};

// Shots: numbering of what we send per shooter and what was already seen (each shot
// and impact travels twice).
class ShotLedger {
public:
    // Gives the shot its number.
    void stamp(Shot& shot);
    // False when it was seen before. Ours count as seen once stamped.
    bool firstTime(const Shot& shot);
    bool firstTime(const ShotImpact& impact);
    void forget(NetId shooter);
    // What to send for our own shots and impacts (`ours`: we simulate that shooter): shots
    // are numbered in place and get `now` when they carry no tick. `count`: how many went in.
    std::vector<Shots> outgoing(std::vector<Shot>& shots, const std::vector<ShotImpact>& impacts,
                                const std::function<bool(NetId)>& ours, Tick now, std::size_t& count);
    // What of a received message is new and from a shooter its sender may speak for.
    Shots fresh(const Shots& in, const std::function<bool(NetId)>& allowed);

private:
    struct Seen {
        std::array<std::uint32_t, 128> keys{};
        std::size_t                    next = 0, count = 0;
    };
    bool firstTime(NetId shooter, std::uint32_t key);
    std::unordered_map<NetId, std::uint16_t> nextSeq_;
    std::unordered_map<NetId, Seen>          seen_;
};

class HostSession {
public:
    HostSession(ITransport& transport, SessionConfig cfg, SessionCallbacks cb = {});

    // Before start(): go on with a session another player hosted until now. We keep the
    // player id we had as a guest, the session keeps its number, and everything the old
    // host kept (and every player's seat) is ours from its last copy.
    void adopt(const Takeover& from);
    bool start(std::uint16_t port);
    // The host's own player id: 0, or the id it had as a guest before it took the session over.
    PlayerId self() const { return self_; }
    std::uint64_t sessionId() const { return sessionId_; }
    // Our own seat: if the session is handed over and we come back as a guest, this makes
    // us the same player again.
    SessionTicket ticket() const { return {sessionId_, ownKey_, self_}; }
    // Who takes the session over if we leave (kNoPlayer = nobody) and where.
    PlayerId heir() const { return heir_; }
    const std::string& heirAddress() const { return heirAddress_; }
    // We are leaving: the heir gets a last copy of what we keep, and everyone is told to
    // go on with the heir as host. Returns the heir (kNoPlayer = there is none, the session
    // ends). Keep calling update() for a moment afterwards so it all gets out.
    PlayerId handOver();
    // Everything we keep for whoever joins later, and every seat: what the heir gets.
    std::vector<std::uint8_t> exportState() const;
    // Seats of players who are not connected right now (their id is kept for them).
    std::vector<PlayerInfo> away() const;
    void update(Tick now);

    // Host's own avatar and host-owned NPCs.
    void publish(const ActorState& s);
    // The same for many actors at once: as few packets as possible, each state preceded
    // by that actor's last `snapshotRepeat` states. Returns how many packets went out.
    std::size_t publishMany(const std::vector<ActorState>& states);
    // Loose objects the host's game is moving / that came to rest / that are gone.
    void sendObjects(std::vector<ObjectState> objects, bool rest);
    // `owner`: whose object it was (kNoPlayer = ours); a copy of someone else's that we
    // picked up is reported with its owner, so the owner removes the original.
    void sendObjectGone(std::uint32_t ref, PlayerId owner = kNoPlayer);
    // Our game ran a trigger box (our own character's walk-in, or a guest's): every guest's
    // game runs it too (TriggerEnter).
    void sendTriggerRan(std::uint32_t trigger, std::uint8_t slot, PlayerId who);
    // We put `count` of an item into a container of the world (below zero: took it out).
    void sendContainer(std::uint32_t container, std::uint32_t item, std::int32_t count);
    // Everything a container holds, for every guest: of our own world (`from` left empty:
    // the host's is the truth), or a guest's word we keep and pass on (`from` = that guest).
    // Something breakable near our own character reached destruction stage `stage`.
    void sendDestruction(std::uint32_t ref, std::uint8_t stage);
    void sendContents(ContainerContents contents);
    // Our own character collected a magazine or a bobblehead (`before`: our save had it
    // before the session; `ref`: the world's copy it was picked up from, which every
    // other game switches off). Every guest gets it, and every guest who joins later.
    // False when it is no news: the party has the record already and no new world copy
    // of it was picked up.
    bool sendCollected(std::uint32_t item, bool before = false, std::uint32_t ref = 0);
    const std::vector<Collected>& collected() const { return collected_; }
    // A quest moved on in our own game. Every guest's game does the same, and every guest
    // who joins later. False when it is no news (the same change was passed on a moment ago).
    bool sendQuest(std::uint32_t quest, QuestChange what, std::uint16_t value);
    const std::vector<QuestProgress>& quests() const { return quests_; }
    // A radio line started in our own game: every guest's game plays the same one.
    void sendRadio(const RadioLine& line);
    // Our own game paid `xp` kill XP for actor `actor` (our id of it): every guest hears.
    void sendKillXp(std::uint32_t actor, std::uint16_t xp);
    // Our own player was handed `count` of `item` as a reward (`quest`: the quest that
    // moved on with it, 0 = a talk only): every guest hears.
    void sendQuestReward(std::uint32_t item, std::uint32_t count, std::uint32_t quest);
    // What one of our actors wears and holds, to every guest.
    void sendNpcGear(const NpcGear& gear);
    // Which co-op game this session is (see CampaignMark): told to every guest, also to
    // those who join later. `saved` = our game just wrote a save.
    void sendCampaign(std::uint64_t campaign, const std::string& hostName, bool saved);
    // A random encounter our game runs (or stopped running), to every guest.
    void sendEncounter(const Encounter& encounter);
    // Our own character opened (`open`) or closed a door, a fridge, a box lid...
    // Our own game built, moved, scrapped or stored something in a settlement (or tells what
    // stood there before the session). Kept for whoever joins later. False when it is no
    // news (scrapped already, or a change to something that is gone).
    bool sendWorkshop(WorkshopChange change);
    // A grenade or mine our own character threw (see Thrown).
    void sendThrown(Thrown thrown);
    // Our own step of a trade with player `trade.to` (see Trade).
    void sendTrade(Trade trade);
    // Our own mark for the party (see PartyPing).
    void sendPartyPing(PartyPing ping);
    // A fire, gas cloud or the like our own game saw appear (see HazardSpawn).
    void sendHazard(HazardSpawn hazard);
    std::size_t workshopKept() const { return built_.size() + scrapped_.size(); }
    void sendOpenState(std::uint32_t ref, bool open);
    // Our own game wants a story choice that cannot be undone: the party votes (see PartyVote).
    void askVote(std::uint32_t quest, std::uint16_t stage);
    // Our own answer in the open vote.
    void castVote(std::uint32_t id, bool yes);
    // A lock our own game saw opened (or locked again): see LockState.
    void sendLockState(std::uint32_t ref, bool locked);
    // The enemy scaling rules of this session: told to every guest now (when they changed)
    // and to whoever joins later.
    void setPartyScaling(const PartyScaling& rules);
    // A bounty or a faction's stance our own game saw change: see FactionState.
    void sendFactionState(FactionState f);
    // News of our own game for every other game: see StoryEvent.
    void sendStory(StoryKind kind, std::uint32_t a, std::uint32_t b, float value);
    // Something our own game saw switched: see WorldSwitch.
    void sendWorldSwitch(WorldSwitch change);
    // Allies (see AllyEvent): what our own game saw or wishes.
    void sendAllyEvent(AllyEvent e);
    // How something stands in our game's settlements or with our companions (SettlementFact):
    // told to every guest, and kept for whoever joins later.
    void sendFact(SettlementFact fact);
    std::size_t factsKept() const { return facts_.size(); }
    // Our own character's light, chems and slowed time, whenever they change: see PlayerFx.
    void sendPlayerFx(bool light, float slow, std::vector<std::uint32_t> chems);
    // Our own character's power armor, whenever it changes: see SuitWear.
    void sendSuitWear(SuitWear wear);
    // Our own character found a holotape or note (`before`: our save had it before the
    // session), or played or read one: see Paper. False when it is no news for the party.
    bool sendPaper(std::uint32_t item, PaperWhat what, bool before = false, std::uint32_t ref = 0);
    std::size_t papersKept() const { return papers_.size(); }
    // How our own character is, whenever that changes (`player` is filled in): see PlayerStatus.
    void sendPlayerStatus(PlayerStatus status);
    // Something that happened to our own character or that it did (`player` is filled in):
    // see CombatFx. Not sent when it says nothing (validCombatFx).
    void sendCombatFx(CombatFx fx);
    // Limbs our own game saw come off an actor (the host's id of it): see LimbsOff.
    void sendLimbsOff(std::uint32_t actor, std::uint32_t limbs);
    // One of our legendary enemies mutated: see Mutation.
    void sendMutation(std::uint32_t actor, std::uint32_t spell);
    // How our game holds its encounter zones, and our character's level: guests are told
    // the zones that are news (all of them when the level changed), and whoever joins
    // later gets them all (see ZoneStates). Returns how many zones went out.
    std::size_t sendZones(std::uint16_t hostLevel, std::uint32_t hours, const std::vector<ZoneInfo>& zones);
    // Which places count as cleared in our game: only what is news goes out. Returns how many.
    std::size_t sendPlaces(const std::vector<PlaceState>& places);
    // What one of our living actors carries (see NpcLoot).
    void sendNpcLoot(const NpcLoot& loot);
    // An actor died in our game where no guest was looking, or (`dead` false) lives again.
    // False when it is no news.
    bool sendFate(std::uint32_t actor, bool dead, bool party);
    const std::unordered_map<std::uint32_t, ActorFate>& fates() const { return fates_; }
    // Whose game runs the NPCs around each player (see wp/stewards.h). `on` false: the
    // host's everywhere (nobody is told anything).
    void setStewardRules(bool on, stewards::Rules rules = {});
    const std::vector<Steward>& stewards() const { return stewards_; }
    PlayerId stewardOf(PlayerId player) const { return stewards::stewardOf(stewards_, player); }
    // Shots our own actors fired and where they landed. Each shot gets its number written
    // into `shots` (an impact names its shot by it). Returns how many were sent; what
    // names a shooter we don't simulate is left out.
    std::size_t sendShots(std::vector<Shot>& shots, const std::vector<ShotImpact>& impacts);
    // The host's sky and clock, for every guest now and every guest who joins later.
    void sendWorld(const WorldState& world);
    // Our own character slept or waited `hours` (see TimeSkip). The answer comes through
    // onTimeSkip: Asked while others still have to lie down, Passed when the time passes.
    void askTimeSkip(float hours);
    // Places our own game has on its map. Only what the party did not know goes out.
    void sendMapMarkers(const std::vector<MarkerState>& markers);
    // The area of the world our own character is in (see PlayerArea); told on change.
    void setArea(std::uint32_t area);
    // Dying in co-op. Our own character went down, or is up again by itself.
    void setLife(bool down);
    // We use one of our stimpaks on `target`. False when it can't be (we are down, no such
    // player); otherwise everyone, we too (onStimpak), hears StimpakUsed.
    bool useStimpak(PlayerId target);
    // Sends `player` (kNoPlayer = everyone) to `place`; they count as up from now on.
    // Returns what was sent, for the host's own game to follow.
    PartyRespawn respawn(PlayerId player, std::uint32_t place);
    bool isDown(PlayerId id) const { return down_.count(id) != 0; }
    // Putting right what drifted apart (wp/drift.h). `guestSaid`: what onStateCheck handed
    // us; `ours`: how the same things stand in our own game, the ones it can tell (same kind
    // and ref; left out = not loaded here, the session's own record answers if it has one).
    // The guest is told what stood differently for long enough. Returns how many it was told.
    std::size_t answerStateCheck(PlayerId guest, const StateCheck& guestSaid, const std::vector<StateEntry>& ours);
    const drift::Stats& driftStats() const { return driftStats_; }
    NetId spawnNpc(std::uint32_t formId);
    // An actor of the host's world that guests should mirror: registers it (once per
    // reference) and tells every guest, and every guest who joins later. Publish its
    // state with publish() and its animation events with sendAnimEvent().
    NetId trackNpc(std::uint32_t refForm, std::uint32_t baseForm);
    // The host stopped sending it. Returns false for anything but a host-owned NPC.
    bool untrackNpc(NetId id);
    bool transferOwnership(NetId id, PlayerId to);
    // The host's own interactions go through the same rules as guests'.
    InteractResult interact(const InteractRequest& req);
    void sendHit(const HitEvent& hit);
    void sendChat(const std::string& text);
    // An animation event of an actor this machine owns (its own avatar).
    // `tick`: when it happened (0 = now).
    bool sendAnimEvent(NetId actor, const std::string& name, Tick tick = 0);
    void kick(PlayerId id);

    NetId avatar() const { return avatar_; }
    const EntityRegistry& registry() const { return registry_; }
    std::vector<PlayerInfo> players() const;
    // The host's difficulty, sent to every guest that joins from now on.
    void setDifficulty(std::uint8_t d) { cfg_.difficulty = d; }

    // The host player's look and gear; also kept for guests who join later.
    void publishAppearance(Appearance a);
    void publishEquipment(Equipment e);
    // Latest look and gear of any player's avatar (revision rises on every change).
    const Appearance* appearanceOf(NetId avatar) const;
    const Equipment* equipmentOf(NetId avatar) const;
    std::size_t droppedSnapshots() const { return droppedSnapshots_; }
    // Smoothed state of an actor owned by a guest.
    std::optional<ActorState> sampleRemote(NetId id, double renderTick) const;
    // Smoothed state now, using the adaptive delay. Use this for drawing.
    std::optional<ActorState> sampleRemoteNow(NetId id, double nowTick) const;
    // The moment of that actor's own clock that sampleRemoteNow shows at `nowTick`: an event
    // stamped with a tick up to this one is due. Nothing known about the actor = nullopt.
    std::optional<double> playbackTick(NetId id, double nowTick) const;
    // Avatars of everyone except the host.
    std::vector<NetId> remoteAvatars() const;
    // Round trip, loss and traffic of every guest's link, by player id.
    std::vector<LinkStats> linkStats() const;
    std::size_t connectionCount() const { return peers_.size(); }

private:
    struct Peer {
        ConnId   conn = 0;
        PlayerId id = kNoPlayer;   // kNoPlayer until Hello is accepted
        std::string name;
        NetId    avatar = kInvalidNetId;
        Tick     lastHeard = 0;
        LinkMeter meter;
        std::string reach;         // where others could connect to this player if it hosted
    };
    // A player's place in the session. It outlives the connection: whoever drops out and
    // comes back with the seat's key is the same player again, and hears what was missed.
    struct Seat {
        std::string   name;
        std::uint64_t key = 0;
        std::uint32_t order = 0;      // seats in the order they were first taken
        Tick          leftAt = 0;     // when its player dropped out (while nobody sits in it)
        // While away: how far the lists of collectibles and quest changes were told, what
        // went into and out of containers, and the rewards handed out.
        std::size_t   collectedTold = 0, questsTold = 0;
        std::map<std::pair<std::uint32_t, std::uint32_t>, std::int32_t> containers;
        std::vector<QuestReward> rewards;
    };
    std::map<PlayerId, Seat> seats_;
    std::uint32_t seatOrder_ = 0;
    PlayerId      self_ = kHostPlayer;
    std::uint64_t sessionId_ = 0;
    std::uint64_t ownKey_ = 0;
    PlayerId      heir_ = kNoPlayer;
    std::string   heirAddress_;
    Tick          lastBackup_ = 0;
    std::uint64_t backupHash_ = 0;
    std::uint32_t backupNo_ = 0;
    bool          handedOver_ = false;
    std::optional<Appearance> adoptedLook_;
    std::optional<Equipment>  adoptedGear_;
    void pickHeir();
    void sendBackup(bool evenIfSame);
    bool importState(const std::vector<std::uint8_t>& bytes);
    void missed(const QuestReward& r, PlayerId by);

    void log(LogLevel l, const std::string& text) const {
        if (cb_.onLog) cb_.onLog(l, text);
    }
    std::uint32_t nowMs() const { return cfg_.clockMs ? cfg_.clockMs() : steadyMs(); }
    void count(Peer& peer, const std::vector<std::uint8_t>& bytes, Channel ch, bool outgoing);
    std::size_t forgedLogged_ = 0;

    void onData(Peer& peer, const std::vector<std::uint8_t>& bytes);
    void onHello(Peer& peer, const Hello& hello);
    void onLeave(ConnId conn);
    void reject(Peer& peer, RejectReason reason, std::string detail);
    void sendTo(Peer& peer, const Message& msg);
    void broadcast(const Message& msg, PlayerId except = kNoPlayer);
    Peer* peerByPlayer(PlayerId id);
    InteractResult decide(const InteractRequest& req, PlayerId by);
    void setLifeOf(PlayerId id, bool down);
    bool decideStimpak(PlayerId by, PlayerId target);
    void checkWipe();

    ITransport&       transport_;
    SessionConfig     cfg_;
    SessionCallbacks  cb_;
    EntityRegistry    registry_;
    NetId             avatar_ = kInvalidNetId;
    Tick              now_ = 0;
    Tick              lastHeartbeat_ = 0;
    std::unordered_map<ConnId, Peer> peers_;
    void setAreaOf(PlayerId id, std::uint32_t area);
    // Encounter zones and cleared places as our game last told them: for whoever joins later.
    std::map<std::uint32_t, ZoneInfo> zones_;
    std::uint16_t zoneHostLevel_ = 0;
    std::uint32_t zoneHours_ = 0;
    std::unordered_map<std::uint32_t, bool> places_;
    void sendZonesTo(Peer& peer);
    // Deaths where not every game was looking (ActorFate), by actor: told to whoever joins
    // later and to a guest past a loading screen.
    std::unordered_map<std::uint32_t, ActorFate> fates_;
    bool noteFate(const ActorFate& f);
    // Who runs the NPCs around whom; worked out once a second.
    bool                 stewardsOn_ = true;
    stewards::Rules      stewardRules_;
    std::vector<Steward> stewards_;
    Tick                 stewardsAt_ = 0;
    Vec3                 ownPos_;
    bool                 haveOwnPos_ = false;
    void electStewards();
    // Every actor a guest runs as a steward is given up (NpcGone to everyone).
    void dropNpcsOf(PlayerId owner);
    std::unordered_set<NetId> claimed_;   // the actors guests announced as stewards (NpcClaim)
    std::unordered_map<PlayerId, std::uint32_t> area_;   // where each player's character is
    // What went into and out of the world's containers this session, summed per container
    // and item: told to whoever joins later.
    std::map<std::pair<std::uint32_t, std::uint32_t>, std::int32_t> containers_;
    void noteContainer(const ContainerChange& c);
    // Magazines and bobbleheads the party collected, in order, and their records.
    std::vector<Collected>            collected_;
    std::unordered_set<std::uint32_t> collectedIds_;
    std::unordered_set<std::uint32_t> collectedRefs_;   // world copies of collectibles picked up
    // Is this pick-up news for the party (a new record, or a new world copy of one)? Keeps it.
    bool noteCollected(const Collected& got);
    // Quest progress this session, in order (told to whoever joins later), and when each
    // change was last passed on: the same one again within kQuestRepeatTicks is an echo.
    std::vector<QuestProgress>        quests_;
    std::map<std::tuple<std::uint32_t, std::uint8_t, std::uint16_t>, Tick> questHeard_;
    bool noteQuest(const QuestProgress& q);
    // The quests that moved on in anyone's game this session. Only these are compared by the
    // drift check: how far the host was in its other quests before the session is the
    // host's own save, and is not pushed onto a guest's.
    std::unordered_set<std::uint32_t> questsMoved_;
    // What was last opened or closed by a player, per reference: told to whoever joins later.
    std::unordered_map<std::uint32_t, bool> openStates_;
    void noteOpenState(const OpenState& o);
    // Which locks were opened or locked again this session, per reference: told to whoever joins later.
    std::unordered_map<std::uint32_t, bool> lockStates_;
    PartyScaling partyScaling_;
    // What of the map the party knows: marker reference -> kMarkerVisible | kMarkerCanTravel.
    std::unordered_map<std::uint32_t, std::uint8_t> markers_;
    std::vector<MarkerState> noteMarkers(const std::vector<MarkerState>& markers);
    void sendMarkersTo(Peer& peer);
    // Sleeping and waiting: the ask that is waiting for the other players' yes.
    struct SkipAsk {
        PlayerId                     first = kNoPlayer;
        float                        hours = 0.f;
        std::unordered_set<PlayerId> yes;
        std::uint32_t                atMs = 0;
    };
    std::optional<SkipAsk> skipAsk_;
    void noteTimeSkip(PlayerId by, float hours);
    void checkTimeSkip();
    void tellTimeSkip(const TimeSkip& t);
    CampaignMark campaign_;  // campaign 0 = not told yet
    // The open trades between players (wp/trade.h), and passing on what the table decides.
    TradeDesk trades_;
    void deliverTrades(const std::vector<TradeDesk::Out>& out);
    void stepTrade(Trade t);
    void noteLockState(const LockState& l);
    // How each faction stands towards the party and towards other factions, as last heard
    // (key: faction, other): told to whoever joins later.
    std::map<std::pair<std::uint32_t, std::uint32_t>, FactionState> factionStates_;
    void noteFactionState(const FactionState& f);
    // The last value a talk or a scene gave each global variable this session: told to whoever joins later.
    std::unordered_map<std::uint32_t, float> worldValues_;
    // False when a StoryEvent is not to be passed on.
    bool noteStory(const StoryEvent& e);
    // How the switched things of the world stand (mines gone, fixtures on or off, turrets
    // off or turned), per reference and kind: told to whoever joins later.
    std::map<std::pair<std::uint32_t, std::uint8_t>, WorldSwitch> switches_;
    void noteWorldSwitch(const WorldSwitch& s);
    // Who follows whom and who can't die, per (actor, kind): told to whoever joins later.
    std::map<std::pair<std::uint32_t, std::uint8_t>, AllyEvent> allies_;
    void noteAlly(const AllyEvent& e);
    // Settlement facts as they stand (SettlementFact), by kind and subject (and by value for
    // Value): told to whoever joins later and to a guest past a loading screen.
    std::map<std::tuple<std::uint8_t, PlayerId, std::uint32_t, std::uint32_t>, SettlementFact> facts_;
    void noteFact(const SettlementFact& f);
    void dropFactsOf(PlayerId maker, std::uint32_t ref);
    // Each player's light, chems and slowed time as last told: for whoever joins later.
    std::map<PlayerId, PlayerFx> fx_;
    // Each player's power armor as last told: for whoever joins later.
    std::map<PlayerId, SuitWear> suits_;
    // Holotapes and notes the party found, in order (each record once, each world copy
    // once), and the ones somebody played or read: for whoever joins later.
    std::vector<Paper>                papers_;
    std::unordered_set<std::uint32_t> paperIds_, paperRefs_, papersRead_;
    // Is this news for the party? Keeps it.
    bool notePaper(const Paper& p);
    // Each player's status as last told: for whoever joins later.
    std::map<PlayerId, PlayerStatus> status_;
    // The limbs each actor has lost (the sum of what every game reported), and the legendary
    // enemies that mutated: for whoever joins later or comes out of a loading screen.
    std::unordered_map<std::uint32_t, std::uint32_t> limbsOff_;
    std::unordered_map<std::uint32_t, std::uint32_t> mutated_;
    // The limbs of `l` that are news; 0 = none.
    std::uint32_t noteLimbsOff(const LimbsOff& l);
    // The party's votes on story choices that cannot be undone.
    VoteBox votes_;
    std::vector<PlayerId> votersNow() const;
    void tellVotes(const std::vector<PartyVote>& steps);
    // How far each breakable thing is broken (highest stage heard): told to whoever joins later.
    std::unordered_map<std::uint32_t, std::uint8_t> destruction_;
    // False when the stage is no news (we already had it or a higher one).
    bool noteDestruction(const Destruction& d);
    // Items of the world itself (ids from the game's files) a player took this session, and
    // who: told to whoever joins later and to a guest past a loading screen. One that is
    // reported lying in the world again (dropped) is taken off the list.
    std::unordered_map<std::uint32_t, PlayerId> worldGone_;
    void noteObjects(const std::vector<ObjectState>& objects);
    void noteGone(const ObjectGone& g);
    // Settlement building (WorkshopChange): what stands where, by (maker, ref): built this
    // session, told by our own game as built before it, or an object of the world that was
    // moved; the objects of the world that were scrapped; and the settlements whose earlier
    // building our game has told in full. Told to whoever joins later and to a guest past a
    // loading screen.
    std::unordered_map<std::uint64_t, WorkshopChange> built_;
    std::unordered_set<std::uint32_t>                 scrapped_;
    std::unordered_set<std::uint32_t>                 workshopsTold_;
    // False when the change is no news or names something we don't know.
    bool noteWorkshop(const WorkshopChange& c);
    void sendWorkshops(Peer& peer);
    // How the world stands now, for a guest past a loading screen (CatchUp): only what is
    // kept as it is now (not the container sums, which are changes, nor what is told once).
    void sendCatchUp(Peer& peer);
    // Putting right what drifted apart: what stood differently in each guest's game, and the
    // session's count of it all.
    std::unordered_map<PlayerId, drift::Referee> referees_;
    drift::Stats                                 driftStats_;
    // How a thing stands by what the session remembers (doors, locks, broken things, items
    // taken), where the host's game can't tell.
    std::optional<std::uint16_t> rememberedState(StateKind kind, std::uint32_t ref) const;
    std::unordered_set<PlayerId> down_;   // players whose character is down
    bool              wipeAsked_ = false; // onWipe was called and not answered yet
    std::uint16_t     respawns_ = 0;
    std::unordered_set<std::uint32_t> openDoors_;
    std::unordered_set<std::uint32_t> takenItems_;
    std::size_t       droppedSnapshots_ = 0;
    std::unordered_map<NetId, SnapshotBuffer> remote_;
    std::unordered_map<NetId, std::deque<ActorState>> sentPast_;  // publishMany: last states per actor
    EventRepeater events_;
    ShotLedger    shotLedger_;
    std::unordered_map<NetId, Appearance> appearance_;
    std::unordered_map<NetId, Equipment> equipment_;
    std::optional<WorldState> world_;  // the last sky and clock sent, for guests who join later
    std::uint32_t lookRevision_ = 0;
};

class ClientSession {
public:
    // Reconnecting: the connection to the host was lost during the session and we are trying
    // to get back in (to the same host, or to the player the session was handed to).
    // TakingOver: the session is ours to host now; see takeover().
    enum class State { Idle, Connecting, InSession, Rejected, Disconnected, Reconnecting, TakingOver };

    ClientSession(ITransport& transport, SessionConfig cfg, SessionCallbacks cb = {});

    bool join(const std::string& address);
    void update(Tick now);
    void leave();

    // Sends a snapshot for an actor this player owns. Returns false if not the owner.
    bool publish(const ActorState& s);
    // The same with repeats (see HostSession::publishMany). States we don't own are left out.
    std::size_t publishMany(const std::vector<ActorState>& states);
    // Loose objects our game is moving / that came to rest / that are gone.
    void sendObjects(std::vector<ObjectState> objects, bool rest);
    // `owner`: whose object it was (kNoPlayer = ours); a copy of someone else's that we
    // picked up is reported with its owner, so the owner removes the original.
    void sendObjectGone(std::uint32_t ref, PlayerId owner = kNoPlayer);
    // Our character walked into a trigger box; the host's game runs it (TriggerEnter).
    void sendTrigger(std::uint32_t trigger, std::uint8_t slot);
    // We put `count` of an item into a container of the world (below zero: took it out).
    void sendContainer(std::uint32_t container, std::uint32_t item, std::int32_t count);
    // What a container holds in our game, for the host: only useful where the host's game
    // has not loaded it.
    // Something breakable near our own character reached destruction stage `stage`.
    void sendDestruction(std::uint32_t ref, std::uint8_t stage);
    void sendContents(ContainerContents contents);
    // Our own character collected a magazine or a bobblehead (`ref`: the world's copy it
    // was picked up from, 0 = none): the host passes it on.
    void sendCollected(std::uint32_t item, std::uint32_t ref = 0);
    // A quest moved on in our own game: the host passes it on.
    void sendQuest(std::uint32_t quest, QuestChange what, std::uint16_t value);
    // Our own game paid `xp` kill XP for actor `actor` (the host's id of it): the host and
    // every other guest hear.
    void sendKillXp(std::uint32_t actor, std::uint16_t xp);
    // Our own player was handed `count` of `item` as a reward (`quest`: the quest that
    // moved on with it, 0 = a talk only): the host and every other guest hear.
    void sendQuestReward(std::uint32_t item, std::uint32_t count, std::uint32_t quest);
    // Our own character opened (`open`) or closed a door, a fridge, a box lid...
    // Our own character built, moved, scrapped or stored something in a settlement: the
    // host decides and passes it on.
    void sendWorkshop(WorkshopChange change);
    // A grenade or mine our own character threw (see Thrown).
    void sendThrown(Thrown thrown);
    // Our own step of a trade with player `trade.to` (see Trade).
    void sendTrade(Trade trade);
    // Our own mark for the party (see PartyPing).
    void sendPartyPing(PartyPing ping);
    // A fire, gas cloud or the like our own game saw appear (see HazardSpawn).
    void sendHazard(HazardSpawn hazard);
    void sendOpenState(std::uint32_t ref, bool open);
    // Our own game wants a story choice that cannot be undone: the party votes (see PartyVote).
    void askVote(std::uint32_t quest, std::uint16_t stage);
    // Our own answer in the open vote.
    void castVote(std::uint32_t id, bool yes);
    // A lock our own game saw opened (or locked again): see LockState.
    void sendLockState(std::uint32_t ref, bool locked);
    // A bounty or a faction's stance our own game saw change: see FactionState.
    void sendFactionState(FactionState f);
    // News of our own game for every other game: see StoryEvent.
    void sendStory(StoryKind kind, std::uint32_t a, std::uint32_t b, float value);
    // Something our own game saw switched: see WorldSwitch.
    void sendWorldSwitch(WorldSwitch change);
    // Allies (see AllyEvent): what our own game saw or wishes.
    void sendAllyEvent(AllyEvent e);
    // A wire we strung, a switch we flipped, or the job we want a settler to have (SettlementFact).
    void sendFact(SettlementFact fact);
    // Our own character's light, chems and slowed time, whenever they change: see PlayerFx.
    void sendPlayerFx(bool light, float slow, std::vector<std::uint32_t> chems);
    // Our own character's power armor, whenever it changes: see SuitWear.
    void sendSuitWear(SuitWear wear);
    // Our own character found a holotape or note, or played or read one: see Paper.
    void sendPaper(std::uint32_t item, PaperWhat what, std::uint32_t ref = 0);
    // How our own character is, whenever that changes (`player` is filled in): see PlayerStatus.
    void sendPlayerStatus(PlayerStatus status);
    // Something that happened to our own character or that it did (`player` is filled in):
    // see CombatFx. Not sent when it says nothing (validCombatFx).
    void sendCombatFx(CombatFx fx);
    // Limbs our own game saw come off an actor (the host's id of it): see LimbsOff.
    void sendLimbsOff(std::uint32_t actor, std::uint32_t limbs);
    // Our own character slept or waited `hours`: asks the host (see TimeSkip).
    void sendTimeSkip(float hours);
    // Places our own game has on its map (at most kMaxMarkersPerMessage a call).
    void sendMapMarkers(std::vector<MarkerState> markers);
    // Shots our own actors fired and where they landed. Each shot gets its number written
    // into `shots` (an impact names its shot by it). Returns how many were sent; what
    // names a shooter we don't simulate is left out.
    std::size_t sendShots(std::vector<Shot>& shots, const std::vector<ShotImpact>& impacts);
    // Dying in co-op: our character went down / is up again by itself; we use one of our
    // stimpaks on `target` (the host answers everyone with StimpakUsed); we are down and
    // give up waiting (the host answers with PartyRespawn for us).
    void setLife(bool down);
    void useStimpak(PlayerId target);
    void giveUp();
    // The area of the world our own character is in (see PlayerArea).
    void setArea(std::uint32_t area);
    // How some things around our character stand in our own game (wp/drift.h): the host
    // compares and answers with what must be put right (onStateFix). Returns how many went.
    std::size_t sendStateCheck(std::vector<StateEntry> entries);
    // An actor died in our game where the host's game was not looking, or lives again.
    void sendFate(std::uint32_t actor, bool dead, bool party);
    // As a steward (see wp/stewards.h): our game runs this actor; ask the host for a net id.
    void claimNpc(std::uint32_t refForm, std::uint32_t baseForm);
    // We no longer run an actor we claimed.
    void releaseNpc(NetId id);
    // What an actor we run wears and holds, and everything it carries.
    void sendNpcGear(const NpcGear& gear);
    void sendNpcLoot(const NpcLoot& loot);
    // Whose game runs the NPCs around each player, as the host last said.
    const std::vector<Steward>& stewards() const { return stewards_; }
    PlayerId stewardOf(PlayerId player) const { return stewards::stewardOf(stewards_, player); }
    // Our own loading screen ended: the host tells us again how the world stands (CatchUp).
    // False before the session starts.
    bool catchUp();
    std::uint16_t requestInteract(InteractRequest req);
    void sendHit(const HitEvent& hit);
    void sendChat(const std::string& text);
    // An animation event of an actor this machine owns (its own avatar).
    // `tick`: when it happened (0 = now).
    bool sendAnimEvent(NetId actor, const std::string& name, Tick tick = 0);
    // This player's look and gear. Returns false before the session starts.
    bool publishAppearance(Appearance a);
    bool publishEquipment(Equipment e);
    const Appearance* appearanceOf(NetId avatar) const;
    const Equipment* equipmentOf(NetId avatar) const;

    // Smoothed state of a remote actor, sampled `delayTicks` behind the newest data.
    std::optional<ActorState> sampleRemote(NetId id, double renderTick) const;
    std::optional<ActorState> sampleRemoteNow(NetId id, double nowTick) const;
    // The newest state received for that actor, as sent: not smoothed and not delayed. For
    // what must be acted on at once (an NPC died on the host).
    std::optional<ActorState> newestRemote(NetId id) const;
    // The moment of that actor's own clock that sampleRemoteNow shows at `nowTick`: an event
    // stamped with a tick up to this one is due. Nothing known about the actor = nullopt.
    std::optional<double> playbackTick(NetId id, double nowTick) const;

    // Which player is the host (0 unless the session was handed over).
    PlayerId hostId() const { return hostId_; }
    // Our seat in the session, known once welcomed: the plugin keeps it on disk.
    SessionTicket ticket() const { return {session_, key_, id_}; }
    // Counts up every time we are welcomed (1 = the first join, more = we came back).
    std::uint32_t welcomes() const { return welcomes_; }
    // Who would take the session over if the host left, as the host told us.
    PlayerId heir() const { return heir_; }
    // State TakingOver: what to start a HostSession from (adopt). Destroy this session after.
    Takeover takeover() const;

    State state() const { return state_; }
    // Why connecting ended without a session and without the host's own answer (it never
    // answered, or the connection closed first). Empty otherwise.
    const std::string& failure() const { return failure_; }
    // The host's difficulty, known once welcomed. The plugin applies it and keeps it locked.
    std::uint8_t hostDifficulty() const { return hostDifficulty_; }
    // The host's DLC and ours (one bit per wp::Dlc), once welcomed.
    std::uint8_t hostDlc() const { return hostDlc_; }
    std::uint8_t ownDlc() const { return dlcMask(cfg_.loadOrder); }
    // Messages not delivered or not sent because their record is of a plugin the other
    // game doesn't have.
    std::uint64_t formsLostIn() const { return lostIn_; }
    std::uint64_t formsLostOut() const { return lostOut_; }
    PlayerId playerId() const { return id_; }
    NetId avatar() const { return avatar_; }
    const EntityRegistry& registry() const { return registry_; }
    const std::unordered_map<PlayerId, std::string>& players() const { return players_; }
    // Avatars of every other player in the session.
    std::vector<NetId> remoteAvatars() const;
    // Round trip, loss and traffic of the link to the host.
    const LinkStats& linkStats() const { return meter_.stats(); }

private:
    void onData(const std::vector<std::uint8_t>& bytes);
    void send(const Message& msg);
    void sendEncoded(const Message& msg);
    void log(LogLevel l, const std::string& text) const {
        if (cb_.onLog) cb_.onLog(l, text);
    }
    std::uint32_t nowMs() const { return cfg_.clockMs ? cfg_.clockMs() : steadyMs(); }
    LinkMeter meter_{kHostPlayer};
    void sendHello();
    // The connection to the host is gone (or the host sent us elsewhere): forget what the
    // host told us about the others and start trying to get back in.
    void lostHost(const std::string& why);
    void tryAgain();
    void endSession(const std::string& why);
    void forgetOthers();

    std::string      address_;            // the host we joined
    std::string      moveTo_;             // the new host's address, when the host handed the session over
    std::uint64_t    session_ = 0;
    std::uint64_t    key_ = 0;
    PlayerId         hostId_ = kHostPlayer;
    std::uint32_t    welcomes_ = 0;
    PlayerId         heir_ = kNoPlayer;
    std::string      heirAddress_;
    bool             goodbye_ = false;    // the host said it was leaving
    bool             left_ = false;       // we left ourselves
    Tick             lastHeard_ = 0;
    Tick             lostAt_ = 0, nextTry_ = 0, tryAt_ = 0;
    int              tries_ = 0;
    bool             tryHeir_ = false;    // the next try goes to the heir's address
    std::string      tryAddress_;
    // The host's copy of what it keeps, as far as it has arrived, and the last whole one.
    std::uint32_t    backupNo_ = 0;
    std::vector<std::vector<std::uint8_t>> backupParts_;
    std::size_t      backupHave_ = 0;
    std::vector<std::uint8_t> backup_;
    // What we last told the host about our own character: told again when we come back.
    std::optional<std::uint32_t> ownArea_;
    bool                         ownDown_ = false;
    std::optional<PlayerFx>      ownFx_;
    std::optional<Appearance>    ownLook_;
    std::optional<Equipment>     ownGear_;

    ITransport&      transport_;
    SessionConfig    cfg_;
    SessionCallbacks cb_;
    State            state_ = State::Idle;
    std::string      failure_;
    bool             connectAsked_ = false;
    Tick             connectAt_ = 0;
    ConnId           conn_ = 0;
    PlayerId         id_ = kNoPlayer;
    NetId            avatar_ = kInvalidNetId;
    std::uint8_t     hostDifficulty_ = kDifficultyNormal;
    std::uint8_t     hostDlc_ = 0;
    FormMap          toLocal_, toHost_;   // the host's record ids <-> ours (identity until welcomed)
    std::uint64_t    lostIn_ = 0, lostOut_ = 0;
    Tick             now_ = 0;
    Tick             lastHeartbeat_ = 0;
    std::uint16_t    nextRequest_ = 1;
    EntityRegistry   registry_;
    std::unordered_map<PlayerId, std::string> players_;
    std::unordered_map<NetId, SnapshotBuffer> remote_;
    std::unordered_map<NetId, std::deque<ActorState>> sentPast_;  // publishMany: last states per actor
    EventRepeater events_;
    ShotLedger    shotLedger_;
    std::unordered_map<NetId, Appearance> appearance_;
    std::unordered_map<NetId, Equipment> equipment_;
    std::uint32_t lookRevision_ = 0;
    std::vector<Steward> stewards_;
};

const char* toString(RejectReason r);

// Shared by both sessions: turns `states` into SnapshotBatch messages, each state preceded
// by that actor's last `repeat` states from `past` (oldest first), and records the new ones.
std::vector<SnapshotBatch> batchWithRepeats(const std::vector<ActorState>& states,
                                            std::unordered_map<NetId, std::deque<ActorState>>& past, int repeat);

}  // namespace wp
