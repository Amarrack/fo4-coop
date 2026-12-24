#pragma once
// Reads Data/F4SE/Plugins/WastelandParty.ini. Phase 0 only: the in-game Co-op
// menu and Steam invites replace these settings in Phase 1.
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

namespace wp::plugin {

struct Settings {
    std::string   mode = "off";        // off | host | join
    std::string   address = "127.0.0.1:27015";
    std::uint16_t port = 27015;
    std::string   name = "Vault Dweller";
    std::uint32_t puppetBase = 0x00020593;  // NPC base form placed for other players

    // Animation sync. The same names must be listed on every PC (it is the same INI file).
    bool                     animSync = true;
    // Graph variables copied from each player to their stand-in. "int:Name" is an int.
    // Names the game's graph lacks are logged as MISSING and do nothing. At most 48 and 32.
    // Only movement and aim: a player's and an NPC's animation don't share their inner
    // state values (retest 9: copying those made things worse), so everything else goes
    // through game actions and the gait settings below.
    std::vector<std::string> animFloats = {"Speed", "Direction", "TurnDelta", "SpeedSmoothed", "TurnDeltaSmoothed",
                                           "Pitch"};
    std::vector<std::string> animBools;
    // When a player's look up/down is sent as the stand-in's aim: gun = while a gun is
    // drawn | drawn = while any weapon (fists too) is drawn | always | never.
    std::string              pitchWhen = "gun";
    // Sprint, draw, put away, attack, block and reload are given to the game as actions
    // on the stand-in (what a key press becomes); the game picks the animation.
    bool                     actionReplay = true;
    // Record of the animation events and states of stand-ins and of real human NPCs.
    bool                     animSpy = true;
    // The gait told to a stand-in's own animation: these whole-number values are set to
    // gaitValues (walk, jog, run, sprint) while it moves, gaitMovingVar to 1 moving / 0
    // standing, and the events are tried in order when it changes between walk and run.
    std::vector<std::string> gaitVars = {"iSyncLocomotionSpeed", "iLocomotionSpeedState"};
    std::vector<int>         gaitValues = {0, 1, 1, 1};  // walk, jog, run, sprint
    std::string              gaitMovingVar = "iSyncIdleLocomotion";
    std::vector<std::string> gaitWalkEvents = {"walkStart", "Walk"};
    std::vector<std::string> gaitJogEvents = {"Jog", "Run"};
    std::vector<std::string> gaitRunEvents = {"Run", "runStart", "Jog"};
    // A stand-in is an NPC to the game, whose AI puts its weapon away and stops its
    // sprint. On: those decisions are refused while its player says otherwise.
    bool                     standinGuard = true;
    // Our own character runs at a slow jog with the weapon away (a character whose intro
    // was skipped keeps the pre-war casual walk): reset its animation set once.
    bool                     fixSlowRun = true;
    // Our own character got up from being down with its animation still crouched, so the
    // crouch key does nothing: the crouch is ended for it (anim_events.h).
    bool                     fixStuckSneak = true;
    // Stuck blur / depth of field from the skipped intro is cleaned up (screen_fx.h).
    bool                     fixBlur = true;
    // In a session the world keeps running while these menus are open (menu_pause.h).
    bool                     menusRun = true;
    std::vector<std::string> menusRunList = {"PauseMenu", "ContainerMenu", "BarterMenu",
                                             "ExamineMenu", "CookingMenu", "BookMenu", "LevelUpMenu",
                                             "MessageBoxMenu", "FavoritesMenu", "TerminalMenu"};
    // menus_run_show_world is gone: the switch it wrote sits elsewhere on game 1.11 and the
    // write corrupted the Esc menu (Dec 20 crash on closing it). The key is read and ignored.
    bool                     menusRunLockControls = true;  // no walking/looking/shooting while such a menu is open
    // The Pip-Boy opens and closes paused, as in the game; once it is up the world runs.
    bool                     menusRunPipboy = true;
    int                      menusRunPipboyDelayMs = 250;  // how long after it opens the world starts again
    // The menus' step runs after the world's step instead of beside it (ui_step.h), which the
    // live Pip-Boy needs: 0 = never (the Pip-Boy pauses), 1 = for the Pip-Boy, 2 = for every running menu.
    int                      menusRunUIAfterWorld = 1;
    bool                     menusRunInBackground = true;  // session: the game runs on while its window is not in front
    bool                     menusRunBlur = false;  // 1 = keep the blurred backdrop (a still picture: the world looks paused)
    // Co-op VATS, Fallout 76 style (vats.h): in a session VATS never slows the world.
    bool                     vatsRealtime = true;
    std::vector<std::string> vatsSettings = {"fVATSTimeMultTargetSelect=1.0", "fVATSPlayerDamageMult=1.0"};
    bool                     vatsTimeGuard = true;  // put the game clock back to x1 while VATS is open
    bool                     vatsProbe = true;      // "vats:" log lines while VATS is open
    bool                     vatsNoCinematic = true;  // shots play from our own view, not the cinematic camera
    // One-off animations: the events our player's graph accepts are replayed on the
    // stand-ins elsewhere. animEventSkip: names never sent.
    bool                     animEvents = true;
    std::vector<std::string> animEventSkip;
    bool                     puppetAi = true;
    // When a stand-in can't walk on its own (KeepOffsetFromActor refused), it is placed
    // exactly and animated from the player's data: AI off so nothing overrides Speed,
    // and these graph events when its player starts and stops moving.
    bool                     slideAiOff = true;
    std::string              animMoveStart = "moveStart";
    std::string              animMoveStop = "moveStop";  // false: EnableAI(false) on stand-ins (teleport mode only)
    std::string              moveMode = "exact";    // exact (teleport, follow) | path
    // Only when action_replay is off: how a stand-in draws and puts away its weapon or
    // fists: native (the actor's own draw function) or papyrus (the DrawWeapon script call).
    std::string              weaponDraw = "native";
    std::string              spawnMethod = "papyrus";  // papyrus (PlaceActorAtMe) | engine
    bool                     puppetCustomBase = false;  // experimental: own NPC-free base per stand-in
    // Use the blank stand-in characters in WastelandParty.esl (one per player slot).
    bool                     standinPlugin = true;
    // Use the second set in the ESL, which takes face and body from the settler (for
    // testing whether placement needs a ready-made face; can't show the player's look).
    bool                     standinTraits = false;
    // Mark our own stand-in records as character-creation face presets, which the game
    // builds the head for at runtime. Ordinary NPCs need a face file made in the Creation
    // Kit, which our stand-ins don't have (the suspected cause of the placement crash).
    bool                     standinRuntimeHead = true;
    // Three seconds after a stand-in appears, check that its head was built from its own
    // face part; if not, have the game rebuild its 3D once (Dec 21: male head on a woman).
    bool                     standinHeadCheck = true;
    // Our own character's head, as drawn on our own screen. 0 = only log what it is built
    // from; 1 = rebuild our character's 3D once when its head isn't built from its own face
    // part (checked a few seconds after a load); 2 = also rebuild it once at the end of
    // every intro skip (Dec 21: a new female character looked right to the other player
    // but kept the wrong head on its own player's screen).
    int                      ownHeadFix = 2;
    // What the custom base is copied from: player (your own base: a complete,
    // non-templated human whose face the game builds at runtime) or puppet_base.
    std::string              standinTemplate = "player";
    bool                     syncLooks = true;    // experimental: face, hair and body on the ESL stand-ins (on since the fifth Steam test)
    // Which parts of the look to copy, for narrowing down problems:
    // sex, race, headparts, colors, body, morphs, bones, skin (or all).
    std::vector<std::string> lookParts = {"all"};
    bool                     syncGear = true;     // equipped armor, clothes and weapons
    bool                     syncMods = true;     // and the parts attached to weapons, the engine's way (on since the fifth Steam test)
    bool                     standinCleanup = true;  // remove stand-ins a save kept from an earlier session
    std::string              physicsStep = "auto";   // auto | off: physics step follows the frame time above 60 FPS
    bool                     requireHighFpsFix = true;  // no hosting or joining without High FPS Physics Fix
    // NPCs of the host's world (npcs.h): sent by the host, followed by each guest's copies.
    bool                     syncNpcs = true;
    float                    npcRangeMeters = 100.f; // around the host's character
    int                      npcMax = 64;            // nearest first
    int                      npcEvery = 1;           // ticks (1/60 s) between two reads on the host (1 = 60 a second)
    // Daily routines: calm actors beyond npc_range or over npc_max are still told, slowly (npcs.h).
    float                    npcRoutineRangeMeters = 220.f;  // npc_routine_range: 0 = off
    int                      npcRoutineMax = 32;             // npc_routine_max
    int                      npcRoutineMs = 330;             // npc_routine_ms: time between two reads of one of them
    // Enemy levels and area refills follow the host (zones.h).
    bool                     syncZones = true;       // sync_zones
    bool                     zoneLevels = true;      // zone_levels: guests' zones are locked at the host's level
    bool                     zoneTimers = true;      // zone_timers: guests' zones refill by the host's clocks
    bool                     zoneUnvisited = true;   // zone_unvisited: a zone the host has not been in gets the host character's level
    bool                     syncCleared = true;     // sync_cleared: the host's "cleared" marks on places
    int                      levelSwap = 1;          // level_swap: 0 off | 1 another name, level or race | 2 any other record
    bool                     npcLoot = true;         // npc_loot: guests' living copies carry what the host's carry
    // Deaths where not every game was looking (fates.h) and whose game runs a far-off area.
    bool                     syncFates = true;       // sync_fates
    bool                     areaStewards = true;    // area_stewards
    float                    areaStewardRangeMeters = 128.f;  // area_steward_range: closer than this, two players share one world
    // Loose objects moved by physics (objects.h).
    bool                     syncObjects = true;
    float                    objectRangeMeters = 40.f;  // around our character
    int                      objectEvery = 3;           // ticks between two looks (3 = 20 a second)
    int                      objectMax = 600;           // objects watched at most, nearest first
    bool                     objectPlace = true;        // 0 = others' reports are only logged, nothing is moved
    // An object another player is moving or carrying is taken out of our own physics for
    // that time, so it can't drop between two of their reports.
    bool                     objectHold = true;
    bool                     objectCopies = true;       // an item someone dropped is placed here too
    bool                     objectHostWorld = true;    // loose objects lie where they lie in the host's world
    bool                     objectPickups = true;      // an item taken from the world is gone for everyone
    // A body someone picks up and carries (holding the grab key) moves on every screen.
    bool                     bodyCarry = true;
    // How a guest's or host's copy of a carried body is moved: auto (glide, and put it at
    // each report instead if gliding turns out not to move bodies) | glide | place.
    std::string              bodyMove = "auto";
    // The network: see the INI.
    int                      snapshotRepeat = 1;     // earlier updates of an actor carried again in each packet (0..3)
    int                      eventRepeat = 2;        // unreliable copies of each action sent at once (0..3)
    bool                     eventTiming = true;     // actions are played at the moment of the movement shown
    float                    playbackDelayMs = 33.f; // how far in the past others are shown on a steady link
    float                    playbackDelayMaxMs = 330.f;
    std::vector<std::string> animFloatsExtra = {"PitchDelta", "DirectionDegrees"};  // added to animFloats
    bool                     npcPlace = true;        // guest: 0 = only watch and log the difference
    std::string              npcHold = "events";     // guest: events = its own game's animation events are refused | none
    bool                     npcEvents = true;       // guest: the host's animation events are replayed
    bool                     npcFurniture = true;    // the host's NPCs at chairs, beds, posts, stations: same on guests
    bool                     npcHealth = true;       // guest: its copies show the host's health
    bool                     npcDeaths = true;       // guest: an actor dead on the host dies here too
    bool                     npcDamage = true;       // guest: its own hits are sent to the host and applied there
    bool                     xpShare = true;         // kill XP goes to every player, whoever in the party made the kill
    bool                     robotParts = true;      // ...and a robot's built-in parts (Automatron) follow the host's
    bool                     npcGear = true;         // guests' copies of the host's actors wear and hold what the host's do
    bool                     npcSpawned = true;      // actors the host's game created while playing are sent, guests place copies
    bool                     npcSuppressLocal = true;  // guest: actors only its own game created are hidden for the session
    bool                     npcFlingGuard = false;  // host: an actor its physics threw skywards is held on the ground (off by default)
    bool                     npcRestrain = false;    // guest: its copies are also restrained by script (Actor.SetRestrained)
    bool                     npcBodies = true;       // guest: a dead actor's body is moved to where the host's came to lie
    bool                     companionTalk = false;  // guest_companion_talk: guests may talk to / command the host's companions
    std::vector<std::string> companionFactions = {"CurrentCompanionFaction", "HasBeenCompanionFaction"};  // editor IDs
    std::vector<std::uint32_t> companionRefs = {0x0001D162};  // always the host's companions (Dogmeat)
    bool                     npcGaitFix = true;      // npc_gait_fix: a host move event our copy refuses is retried after MoveStart
    int                      npcDeadResend = 15;     // npc_dead_resend: host tells guests again every N s that a body near them is dead (0 = off)
    bool                     npcNativeKill = true;   // npc_native_kill: guest uses the game's own kill when script kills fail
    bool                     npcRaise = true;        // npc_raise: guest brings a copy back to life that is dead here but alive on the host
    int                      npcSuppressAfter = 2;   // npc_suppress_after: s before an actor only the guest's game has is hidden
    bool                     shotProbe = true;       // log every projectile the game launches and every impact (shots.h)
    bool                     standinShotsHarmless = true;  // a stand-in's bullets do no damage here (its player's game reports the hits)
    bool                     standinSilent = true;   // stand-ins never speak: unaggressive, helping nobody, voice lines cut off
    bool                     reviveInstant = true;   // a healed player's "down" timer is cut short instead of waited out
    bool                     syncContainers = true;  // what a player takes from or puts into a world container is done on every PC
    bool                     encounterSync = true;   // encounter_sync: random encounters are rolled by the host's game only
    std::vector<std::string> encounterScripts = {"RETriggerScript"};  // encounter_scripts: scripts that mark a random-encounter box
    bool                     encounterMirror = true; // encounter_mirror: a guest's game runs the host's random encounter too (lines, trade, props)
    int                      encounterSkipCode = 0;  // encounter_skip_code: the story manager's "passed over, go on" answer
    bool                     hostQuests = true;      // host_quests: settlement attacks and radiant quests are rolled by the host's game only
    std::vector<std::string> hostQuestNames = {"Workshop*Attack*", "MinRecruit*", "MinRadiantOwned*"};  // host_quest_names: their editor IDs (* = anything)
    bool                     syncSettlements = true;     // sync_settlements: settlements.h as a whole
    bool                     settlementRatings = true;   // settlement_ratings: the host's workbench values (food, water, power, beds...) are everyone's
    bool                     settlementOwnership = true; // settlement_ownership: a settlement the host owns can be used by a guest
    bool                     settlementJobs = true;      // settlement_jobs: who works where and who owns which bed
    bool                     settlementWires = true;     // settlement_wires: wires are strung the same in every game
    bool                     settlementSwitches = true;  // settlement_switches: switches, powered doors and gates that were built
    bool                     settlementTurrets = true;   // settlement_turrets: a guest's turret stands (and fights) in the host's game
    bool                     workshopHostCounts = true;  // workshop_host_counts: a guest's objects count in the host's settlement
    bool                     companionAffinity = true;   // companion_affinity: the host's companions' affinity is set in a guest's game too
    std::vector<std::string> settlementValues = {"Workshop*"};  // settlement_values: actor values read from a workbench (editor IDs, * = anything)
    std::vector<std::string> companionValues = {"CA_*"};        // companion_values: actor values read from a companion
    bool                     npcFetch = true;        // npc_fetch: a guest's copy standing somewhere else is brought to where the host has it
    bool                     triggerSync = true;     // a guest's walk into a trigger box (ambush, encounter) is run by the host's game only
    bool                     containerTruth = true;  // ... and a guest's containers are made to hold what the host's hold
    bool                     shareCollectibles = true;   // a magazine or bobblehead anyone collects is given to every player
    bool                     collectibleFallback = true; // ... and its perk or stat is given directly when the item alone did not
    bool                     questSync = true;       // quest stages, objectives and completions are the party's (quests.h)
    bool                     questObjectives = true; // ... objectives too, not only stages
    bool                     questRewards = true;    // what a talk or quest hands one player, every player is given (rewards.h)
    bool                     questCatchUp = true;    // ... and a late joiner's game catches up on this session's changes
    std::vector<std::string> questSkip = {"MQ101*", "COM*", "Followers"};  // editor IDs never shared; * = starts with
    bool                     driftCheck = true;      // drift_check: a guest's game is compared with the host's and put right
    float                    driftCheckSeconds = 3.f; // drift_check_seconds: time between two looks
    int                      driftCheckMax = 96;     // drift_check_max: things sent to compare per look
    float                    driftCheckRange = 60.f; // drift_check_range: meters around our character
    std::vector<std::string> driftCheckKinds = {"doors", "locks", "destruction", "items", "actors", "quests"};
    bool                     syncDoors = true;       // doors, fridges and lids a player opens or closes do the same on every PC
    bool                     coopSaves = true;        // in a session the plugin saves the game itself under its own names (saves.h)
    int                      coopSaveMinutes = 10;    // ... after this many minutes without any save (0 = never by the clock)
    bool                     coopSaveWithHost = true; // ... on a guest's PC whenever the host's game saves
    bool                     coopSaveOnLeave = true;  // ... and once more when the session is over
    bool                     saveBackup = true;       // copy the quicksave, autosaves and exit save aside when a session starts
    int                      saveBackupKeep = 3;      // ... and keep this many sets of copies
    bool                     partyVote = true;       // a story choice that shuts a faction out is held until the party has voted (votes.h)
    int                      voteSeconds = 60;       // host: how long a vote stays open
    int                      voteRetrySeconds = 120; // after a no, how long until the game may ask for the same choice again
    int                      voteKeyYes = 0x76;      // virtual-key codes; F7 and F8
    int                      voteKeyNo = 0x77;
    std::vector<std::string> voteChoices = {"InstMassFusion:30:brotherhood", "BoS303:20:institute", "BoS302B:30:railroad",
                                            "RRKickOut:100:railroad",       "RR201:780:institute", "MinDestBoS:300:brotherhood"};
    std::vector<std::string> voteGrants = {"RRDeaconBetrayal:100:railroad"};  // set by the game when the fight is on already: no vote after it
    bool                     syncLocks = true;       // a lock opened in one game (terminal, lockpick, key) is open in every game
    bool                     syncVendors = true;     // vendor stock, caps and sold items are the same in every game (vendors.h)
    bool                     syncCrimes = true;      // bounties and factions turned hostile are shared by the party (crimes.h)
    bool                     syncTalks = true;       // who talks to which NPC is told to the others (talks.h)
    bool                     talkLock = true;        // ... and an NPC someone talks to can't be talked to by the others
    bool                     talkHold = true;        // ... and the host keeps it standing while a guest talks to it
    bool                     talkNotice = true;      // ... with a line on screen saying who talks to whom
    bool                     talkWorldValues = true; // global variables a talk sets are set in every game
    std::vector<std::string> talkValueSkip = {"GameHour", "GameDay", "GameMonth", "GameYear", "GameDaysPassed", "TimeScale"};
    bool                     syncScenes = true;      // the host's scripted scenes start and end in every guest's game (scenes.h)
    int                      sceneStopAfter = 20;    // seconds a guest's scene may outlast the host's; 0 = never ended here
    std::vector<std::string> sceneSkip = {"MQ101*"}; // quests (editor IDs) whose scenes are left alone; * = starts with
    bool                     syncCrafting = true;    // what is made or modified at a station is told to the others (crafting.h)
    bool                     craftNotice = true;     // ... with a line on screen
    bool                     syncUses = true;        // a switch, button or trap piece one player uses is used in every game (switches.h)
    bool                     syncMines = true;       // a mine of the world picked up or set off in one game is gone (or goes off) in every game
    bool                     syncFixtures = true;    // what a terminal or script switches on or off (laser grid, force field, light) is so in every game
    bool                     syncActorSwitches = true; // turrets and robots switched off, turned on everyone or self-destructed at a terminal
    bool                     syncLight = true;       // a player's Pip-Boy light / headlamp shines at its stand-in on every PC
    std::uint32_t            lightForm = 0x0001ED2D; // ... the light record placed there (the game's own Pip-Boy light)
    bool                     syncChems = true;       // a stand-in takes the chems, drinks and food its player took
    bool                     chemSlowTime = false;   // false: in a session Jet and other slow-time chems don't slow time at all
    bool                     syncSlowTime = true;    // with chemSlowTime: the slowdown holds in every game, not just the taker's
    bool                     syncSuitWear = true;    // a player's power armor wear is told to the party (suit.h)
    bool                     suitPieces = true;      // ... a piece that broke comes off that player's stand-in too
    bool                     suitCorePlate = true;   // ... the fusion core charge shows on that player's nameplate
    bool                     suitCoreWarn = true;    // ... a line on screen when a friend's core runs low or is empty
    bool                     syncJetpack = true;     // ... whether its jetpack is firing
    bool                     jetpackSound = true;    // ... with the thrust sound at the stand-in
    std::uint32_t            jetpackSoundForm = 0x0012440D; // ... the sound record (the game's OBJRocketPackLPM)
    bool                     sharePapers = true;     // a holotape or note anyone finds, every player gets a copy of (papers.h)
    bool                     paperNews = true;       // ... with a line on screen saying who found or plays what
    bool                     holotapeListenTogether = true; // ... a holotape one player plays also plays for the players nearby
    std::vector<std::uint32_t> paperSkip;            // ... records never shared
    bool                     syncGore = true;        // a limb that comes off an actor in one game comes off in every game
    bool                     syncAllies = true;      // a creature one player calms, frightens or incites is so in every game (allies.h)
    std::vector<int>         allyEffectKinds = {6, 7, 8, 10, 24, 38};  // ... the effect kinds told: calm, demoralize, frenzy, command, turn, rally
    std::vector<std::uint32_t> allyEffectSpells;     // ... and spells told whatever their kind (hex record ids)
    bool                     companionShare = true;  // a guest can ask the host's companion to follow it and look into what it carries
    int                      companionFollowKey = 0x4B;  // virtual-key code; 0x4B = K
    int                      companionTradeKey = 0x4C;   // virtual-key code; 0x4C = L
    float                    companionReach = 4.f;   // meters a guest may stand from the companion for those keys
    bool                     syncEssential = true;   // who can't die (essential, protected) is the host's word; guests' copies follow
    bool                     syncCalls = true;       // signals that call help are set off by one game only (allies.h)
    std::vector<std::uint32_t> callGuns = {0x001025AC};                              // flare gun: the host's game sets it off
    std::vector<std::uint32_t> callThrowsHost = {0x0012E2CA, 0x000589F2, 0x00174F8F};  // artillery smoke, synth relay grenade, Institute beacon
    std::vector<std::uint32_t> callThrowsOwn = {0x00056917};                         // vertibird signal grenade: the caller's own game
    bool                     syncStatus = true;      // a player's crippled limbs, radiation, addictions and illnesses are told to the others
    bool                     statusPlate = true;     // ... and shown on the nameplate over its stand-in
    bool                     statusLimbs = true;     // ... its stand-in gets the same limbs crippled (it limps)
    bool                     statusPerks = true;     // ... the host's stand-in of a player holds its damage, Ricochet and sneak perks
    bool                     syncStagger = true;     // a player that is staggered staggers on every PC
    bool                     syncKnockdown = true;   // a player knocked off its feet falls on every PC
    float                    knockdownSeconds = 8.f; // ... the longest its stand-in is left lying before it is stood up anyway
    bool                     syncPerkFx = true;      // Bloody Mess, Idiot Savant and the Mysterious Stranger of one player show for all
    bool                     syncWeaponFx = true;    // what a player's hit sets off (explosive bullets, burning, freezing ...) shows for all
    bool                     weaponFxHost = true;    // ... the host's game also gives its enemy the effects that do no damage (frozen, slowed)
    bool                     standinBlastDefuse = true; // the missile or explosive bullet our game fires for a stand-in loses its explosion
    bool                     syncLegendary = true;   // the host's legendary enemies and their mutations are everyone's
    bool                     legendarySwap = true;   // ... a guest shows the host's kind where its own copy is legendary/plain the other way
    bool                     legendaryHold = true;   // ... a guest's copy never mutates on its own, only when the host's does
    // Shots, landings, hazards and jumps (shot_sync.h, hazards.h, puppets.h).
    bool                     syncShots = true;            // every projectile a player fires is told; their stand-in fires the same
    bool                     standinShotAim = true;       // a stand-in's shot is turned onto its player's line
    bool                     standinShotFill = true;      // a told shot the stand-in did not fire is fired for it
    bool                     shotImpactFill = true;       // a told landing our copy missed gets the weapon's impact effect
    bool                     syncHazards = true;          // fire, gas and radiation left behind burn in every game
    std::vector<std::string> animEventRetry{"reloadStart", "JumpStart", "jumpFall", "jumpLand"};  // refused one-off events tried again
    bool                     jumpWatch = true;            // a stand-in's jump state is held to its player's last jump event
    bool                     syncThrows = true;           // a thrown grenade or laid mine flies, lies and blows up the same in every game
    bool                     standinGrenadeDefuse = true; // the grenade our game launches for a stand-in loses its explosion and is removed
    bool                     syncDestruction = true; // barrels, cars... that burn or blow up in one game do so in every game
    bool                     syncWorkshop = true;       // what a player builds, moves, scraps or stores in a settlement is so on every PC
    bool                     workshopHostWorld = true;  // ... the host's settlement is the one everyone sees (a guest's own is hidden)
    bool                     workshopMaterials = true;  // ... and a guest's building pays from and into the host's workbench
    bool                     radioSync = true;       // every PC's radio stations play the host's lines, in step (radio.h)
    bool                     radioRestart = true;    // guest: a station out of step is started over (radio.h)
    bool                     forceDifficulty = true;   // a guest's game plays on the host's difficulty (Survival included) for the session
    bool                     restoreDifficulty = true; // ... and goes back to its own when the session ends
    bool                     syncFurniture = true;   // a stand-in goes into the crafting station, chair or bed its player uses
    bool                     furnitureLock = true;   // ... and nobody else can use that piece meanwhile
    bool                     syncPowerArmor = true;  // a stand-in gets into and out of the same power armor frame as its player
    bool                     powerArmorAnimated = true;  // ... with the game's enter animation first (else at once)
    bool                     npcCleanup = true;      // after a load: undo what a save kept from a session (copies, hidden actors)
    // Who enemies attack (host): see wp/threat.h. Percentages and seconds as in the INI.
    bool                     aggroRules = true;      // the host works out each enemy's target by the threat rules
    bool                     aggroOrder = true;      // ... and tells the enemy (0 = work out and log only)
    bool                     aggroSight = true;      // line of sight is asked from the game (0 = everyone counts as seen)
    float                    aggroStick = 30.f;      // % more threat needed to switch
    float                    aggroSpread = 60.f;     // % of the enemies that may go for one player
    float                    aggroRange = 50.f;      // m: beyond it a player is dropped
    float                    aggroLostSight = 3.f;   // s out of sight before a player is lost
    float                    aggroTauntHit = 25.f;   // % of an enemy's full health in one hit = taunt
    float                    aggroTauntTime = 4.f;   // s a taunt holds
    float                    aggroStealth = 25.f;    // % of the usual threat a sneaking player builds
    float                    aggroHelpers = 50.f;    // % of a companion's or turret's damage counted for its player
    // Damage to players, worked out where the attacker is simulated.
    bool                     standinVulnerable = true;  // host: stand-ins can be hit; what they lose goes to their player
    bool                     playerDamage = true;       // we take the damage the host worked out for us
    bool                     standinTeammate = true;    // stand-ins count as the players' teammates (allies leave them alone)
    bool                     friendlyFire = false;      // a player's own attacks hurt other players
    bool                     partyHitsGuard = true;     // friendly_fire 0: health damage between players is given back (party_hits.h)
    // Enemy scaling with the party's size (scaling.h). The host's values apply to the session.
    int                      enemyScaling = 1;            // 0 off, 1 normal, 2 hard
    int                      enemyScalingHealth = -1;     // % enemy health per extra player (-1 = the mode's)
    int                      enemyScalingDamage = -1;     // % enemy damage per extra player (-1 = the mode's)
    int                      enemyScalingLegendary = -1;  // % legendary chance per extra player (-1 = the mode's)
    int                      enemyScalingRange = 0;       // meters around a fight in which players count (0 = the mode's)
    bool                     partyShotsPass = true;     // friendly_fire 0: a party bullet that would land on a party member lands on nothing
    bool                     playerEssential = true;    // in a session our character goes down and gets up instead of dying
    // Dying in co-op (party_life.h).
    bool                     downed = true;             // at no health a player goes down and waits for a stimpak
    int                      reviveKey = 0x48;          // virtual-key code; 0x48 = H
    float                    reviveHealth = 30.f;       // % of full health after a revive; also what a partner's stimpak heals
    float                    reviveRange = 3.f;         // m to the partner for the key
    // DLC (dlc.h). dlcRule: who may join the host when the players own different DLC
    // (0 the same DLC, 1 a guest needs every DLC the host has, 2 anyone). dlcRespawn: a party
    // that falls in Far Harbor or Nuka-World regroups there, not in the Commonwealth.
    int                      dlcRule = 0;
    bool                     dlcRespawn = true;
    float                    wipeCaps = 10.f;           // % of our caps left where we fell when we respawn
    float                    giveUpSeconds = 3.f;       // s the key is held, while down, to give up and respawn alone
    bool                     syncWeather = true;        // guests show the host's weather
    bool                     syncTime = true;           // guests run on the host's clock
    // Coming back and host handover (see docs: "Dropping out and coming back").
    int                      rejoinSeconds = 120;       // a guest that lost the host keeps trying this long (0 = off)
    bool                     hostHandover = true;       // the session goes on with a guest as host when the host leaves
    int                      handoverWaitSeconds = 15;  // host unreachable this long: the named guest takes over
    int                      partySleep = 1;            // 1 = sleep/wait passes time once every player has; 0 = one player is enough
    bool                     syncMapMarkers = true;     // a place one player finds is on everyone's map
    bool                     syncWeapons = true;  // weapons too (armor and clothes only when off)
    // For narrowing down a gear crash: form ids never to put on a stand-in, and
    // how many items to put on at most (0 = no limit).
    std::vector<std::uint32_t> gearSkip;
    int                      gearLimit = 0;
    // Hats, helmets, masks and other items that cover the hair or face. Putting one on a
    // stand-in crashed the game in testing (the game rebuilds the head), so off for now.
    bool                     gearHead = true;
    // Hide the stand-in (Disable) while its gear changes, then show it again (Enable),
    // so the game builds the body once with everything on instead of while it is drawn.
    bool                     gearHidden = false;
    // How gear is put on: papyrus (EquipItem) or native (the engine's equip manager,
    // no Papyrus; ignores weapon and armor mods for now).
    std::string              gearMethod = "native";
    // Engine detail, only to change if a crash report points at it: the vtable slot of
    // the Papyrus VM's CreateObject(name, object). 0x17 on 1.11.240.
    std::size_t              papyrusCreateSlot = 0x17;

    // In-game UI (drawn with Dear ImGui over the game).
    bool          overlay = true;       // Co-op window and party frames
    int           menuKey = 0x75;       // virtual-key code; 0x75 = F6
    bool          partyFrames = true;
    // Trading between players (trade.h).
    bool          trade = true;
    int           tradeKey = 0x4A;      // virtual-key code; 0x4A = J
    float         tradeRange = 5.f;     // m to the other player to ask; 0 = anywhere
    // Pings (pings.h): mark a spot or an enemy for the party.
    bool          pings = true;
    int           pingKey = 0x47;       // virtual-key code; 0x47 = G
    float         pingSeconds = 30.f;   // how long a marker stays
    float         pingRange = 200.f;    // m: how far away something can be marked
    bool          pingRay = true;       // use the game's ray pick to find where the line of sight ends
    // JOIN GAME on the main menu (menu_join.h): friends who host, pick a character, load and join.
    bool          mainMenuJoin = true;
    // Nameplates over the other players' heads (nameplates.h): name and health bar, fully
    // shown up to nameplateFadeStart meters away, fading out by nameplateFadeEnd.
    bool          nameplates = true;
    float         nameplateFadeStart = 20.f;
    float         nameplateFadeEnd = 60.f;

    // Intro skip (see intro_skip.h): new games go from character creation to Sanctuary.
    bool          skipIntro = true;
    bool          introSkipSpecial = true;  // S.P.E.C.I.A.L. menu after the mirror
    bool          introSkipRadio = true;    // turn the radios on in a skipped game (MQ102 stage 15)
    bool          introSkipHud = true;      // give the full HUD back after a skipped intro (and on load)
    bool          introSkipMovie = true;      // close the "War never changes" film as it starts
    bool          introSkipMirrorTalk = true; // no talk at the mirror: straight to the face editor
    bool          introSkipStarterKit = true; // 10mm pistol + 60 rounds for the new character
    std::string   introSkipCommands = "setstage MQ101SanctuaryHills 1000 | setstage MQ101Vault111 1000 | setstage MQ101PlayerComments 1000 | stopquest MQ101KelloggSequence | stopquest MQ101Radio | stopquest MQ101TVStation | setstage MQ101 1000 | set GameYear to 2287 | player.additem 0001EED7 1 | player.equipitem 0001EED7 | player.additem 00021B3B 1 | player.equipitem 00021B3B | setstage MQ102 10 | setstage MQ102 15 | wait 1 | coc SanctuaryExt";

    // Diagnostics (see diag.h). Levels: trace, debug, info, warn, error, off.
    std::string   logLevel = "debug";   // every category
    // Per category, from keys like log_net = trace: (category, level).
    std::vector<std::pair<std::string, std::string>> logCategories;
    int           logKeep = 10;         // session logs kept in F4SE\WastelandParty
    std::string   crashDump = "small";  // minidump on a crash: small | full | off
    int           loadStuckSeconds = 45;  // a loading screen up this long is logged as stuck, with a hang dump (0 = off)
    int           standinStateEvery = 5;  // seconds between stand-in state lines (0 = off)
    float         driftWarnMeters = 4.f;  // log when a stand-in is this far from its player
};

// Reads the INI, then the player's own choices from the user INI (if set), which win.
Settings loadSettings(const std::string& path);
// Documents\My Games\Fallout4\F4SE\WastelandParty\user.ini: the name, address and port
// typed in the Co-op window. Kept outside the game folder, so updating the mod keeps them.
void setUserIniPath(const std::string& path);
const std::string& userIniPath();
// Sets `key = value` in the INI, replacing the key's line or adding one at the end.
bool saveSetting(const std::string& path, const std::string& key, const std::string& value);

}  // namespace wp::plugin
