# Roadmap and to-do list

Every phase from the [design doc](DESIGN.md#roadmap-and-mvp), with what each one delivers, the test that
closes it (the gate), and where each item stands. Last updated Dec 20, 2026, at main `a9f12de`
(protocol 18).

A box is ticked only once the item has worked in a real two-player test. Everything else carries a mark:

| Mark | Meaning |
| --- | --- |
| ✅ | Built and seen working in a game test |
| 🧪 | Built and on `main`, waiting for a game test |
| 🔨 | Partly built (the note says what is missing) |
| ⬜ | Not started |

To update this page, change the mark and tick the box in the same edit. The PR or commit that built an
item goes in brackets after it.

## Overview

| Phase | Goal | Gate | Status |
| --- | --- | --- | --- |
| 0. Foundations | Plugin loads, networking core, bot | A bot joins an in-game host and exchanges heartbeats | ✅ Passed Dec 13 |
| 1. MVP: walk and fight together | Two friends clear Concord | 2 players, 2 PCs, 30 minutes in Concord, no crash, no visible desync | 🔨 In progress |
| 2. A real session | Four players, a long session | 2 hours, 4 players, survives one forced disconnect | 🔨 A few items built early |
| 3. Play the story | Quests and dialogue together | Main quest through Diamond City, no console commands | ⬜ |
| 4. Fallout-specific systems | VATS, settlements, power armor, Vertibirds | Public beta on Nexus Mods | 🔨 VATS started |

---

## Phase 0: Foundations ✅

**Delivers:** the base everything else stands on. **Gate:** a bot connects to an in-game host and
exchanges heartbeats. Passed Dec 13, 2026.

- [x] ✅ CommonLibF4 plugin that loads on 1.11.240 through F4SE 0.7.9
- [x] ✅ Logging, crash capture with module and offset, report bundle
- [x] ✅ Game-agnostic networking core (`core/`) with unit tests
- [x] ✅ Headless bot client (`tools/bot`) with movement patterns and bad-connection options
- [x] ✅ CI builds the DLL, the ESL and the bot on Windows

---

## Phase 1: MVP, walk and fight together 🔨

**Delivers:** "two friends walk out of Sanctuary and clear Concord together": invite, see each other,
fight the same raiders, loot the same bodies.
**Gate:** two players on two PCs clear Concord in a 30-minute session with no crash and no visible
desync, and the desync detector logs nothing it could not correct.

### Connecting

- [x] ✅ F6 co-op window: host, join, chat, party list, Debug tab
- [x] ✅ Steam lobby, invites and Steam relay (no port forwarding)
- [x] ✅ Direct IP fallback (ENet)
- [ ] 🔨 Co-op screen on the main menu: JOIN GAME lists the Steam friends who host, takes one of your characters or a new one, loads it and joins by itself (untested in game); hosting still starts from the F6 window
- [ ] 🔨 Join handshake: the protocol version and the official DLC are checked (INI `dlc_rule`); record ids are matched by plugin name, so other DLC or Creation Club content doesn't mix up ids. The game version and the rest of the mod list are not compared yet
- [ ] ⬜ Mod-list check on joining, with a warning that names the differences
- [ ] 🧪 Host's difficulty applied to guests and locked, Survival rules included (PR 12)
- [ ] ⬜ Host's save sent to joining guests, with a progress bar
- [ ] ⬜ Character transplant onto the host's world
- [ ] 🔨 Save hygiene: copies the session made are undone after a load; the quicksave, autosaves and exit save are copied aside when a session starts; saves made in a session are noted; stand-ins and session flags can still reach a save
- [x] ✅ Intro skip for new games
- [ ] 🧪 Frame rate: every PC runs High FPS Physics Fix, co-op refuses to start without it
- [ ] 🧪 Load-screen watchdog: a stuck loading screen is logged with a dump (PR 12)

### Seeing each other

- [x] ✅ Stand-ins in the player's live gear and weapons
- [x] ✅ Stand-ins move with real animations (walk, run, sneak, jump, attacks)
- [ ] 🔨 Stand-ins show the player's own face and body: head parts, morphs, bones, hair colour (built); skin tone, face tint layers and body skin colour (protocol 21, untested) (Nick: near the very end)
- [ ] 🧪 Stand-ins never act like NPCs: no AI fights, no chatter, no talking to them
- [ ] 🧪 Areas: a stand-in disappears when its player goes into another interior and comes back with them
- [ ] 🔨 Stay together: area tracking is built; the rule that keeps the party in the host's area is not
- [x] ✅ Party frames on the left: names and health
- [ ] 🧪 Nameplates over heads with name, health bar and distance fade (PR 32)
- [ ] ⬜ Ping, packet loss and bandwidth in the F6 window
- [ ] 🔨 Forward lean of a friend's stand-in ("Michael Jackson"): cause unknown, logging added

### NPCs and combat

- [x] ✅ Host-owned NPC movement and animation (Codsworth in sync)
- [ ] 🧪 Health, deaths and hits on NPCs owned by the host (bodies told again to guests, stubborn copies killed harder, guest hits without health bounce: enemy-sync PR)
- [ ] 🧪 Enemies hit other players: a hit on a stand-in reaches that player
- [ ] 🧪 Enemies the host's game spawns appear for guests
- [ ] 🧪 Threat rules: who each enemy attacks (damage, distance, sight, taunt, stealth)
- [ ] 🔨 Guest world suppression: guest-only spawns are hidden and ambush triggers run on the host (PR 6); guest AI and quest scripts still run (what a guest's quest scripts change is shared with the party, PR 28)
- [ ] 🔨 Random encounters rolled by the host only (`encounter_sync`) and run in every guest's game too (`encounter_mirror`, protocol 31): a guest's game never rolls its own; the host tells which quest it rolled from which box and who fills its roles, the guest's story manager starts that quest and no other, and the guest's own actors of the same roles show the host's (so they keep their lines and trade). Built, untested. Not yet: encounter things (mines, chests) acting the same on both PCs beyond being there
- [ ] 🧪 Host-rolled loot: containers show the host's contents; which enemy is legendary and when it mutates is the host's word (`legendary:` log lines); living enemies carry the host's caps, ammo, chems and junk (`npc_loot`). Built, untested
- [ ] 🧪 Enemy levels follow the host: every area is locked at the level the host's game locked it at (or would, for the host's character), and an enemy already standing there that is of another kind than the host's is swapped for the host's kind (`sync_zones`, `level_swap`, `zones:` log lines). Built, untested
- [ ] 🧪 Deaths where not every game was looking: what a guest kills alone, or the host kills while a guest is elsewhere, is dead in every game when it gets there (`sync_fates`, `fates:` log lines). Built, untested
- [ ] 🧪 An area only guests have loaded: when two or more guests are there, the lowest player number's game runs its NPCs and the others follow it (`area_stewards`). Built, untested, needs three players to test. Not yet: threat rules and legendary mutation there, the host taking over mid-fight keeps its own positions and health
- [ ] 🧪 NPC daily routines: calm NPCs beyond the full-rate range or limit still follow the host's game, a few times a second (`npc_routine_range`). Built, untested
- [ ] 🧪 Weapon fire seen by everyone: every projectile a player fires and where it lands is sent; the stand-in's own shot is turned onto the real line, a shot it did not fire is fired for it (flash, bang, tracer), a missed landing gets the weapon's impact effect; reloads and jumps the stand-in refused are tried again (this branch, untested)
- [ ] 🧪 Lingering hazards: fire left by a molotov, burning oil, gas and radiation from a weapon or trap are placed in every game that has none at that spot (this branch, untested)
- [ ] 🔨 Grenades and explosions: burning and exploding barrels and cars (PR 9); thrown grenades, molotovs and laid mines fly and blow up the same for everyone (thrower's game flies them, untested); missiles not yet
- [ ] ⬜ NPC combat state: stagger, knockdown, crippled limbs, fleeing
- [ ] 🧪 Desync detector with auto-correct: every few seconds a guest's game is compared with the host's (doors, locks, breakable things, world items, actors alive or dead, quests moved this session) and put right; INI `drift_check` (protocol 33). Not compared yet: containers' contents, settlement objects, where things lie
- [ ] 🔨 Missing forms: unknown records are logged; skipping them cleanly everywhere is not checked
- [ ] 🧪 Shared kill XP for the party (PR 4); every kill pays every player, hit or not, near or far (KillXp, protocol 26)
- [ ] 🧪 Companions: guests can't talk to the host's companions; Dogmeat keeps up (PR 11, in the test build)

### The world

- [x] ✅ Loose objects: items knocked around or thrown move the same for everyone
- [ ] 🧪 Carried objects held still stay in the carrier's hands
- [ ] 🧪 Dropped items (ammo piles and gear) seen by everyone (PR 5)
- [ ] 🔨 A world item picked up into the inventory and dropped again shows up for everyone (built, untested)
- [ ] 🧪 Carried bodies synced like items (PR 7; Dec 20 test: the guest's body didn't move, now moved with MoveTo, protocol 23)
- [ ] 🧪 Container looting shared, host's contents are the truth; bodies too (protocol 23: Dec 20 test showed the guest's raider still had its own Knuckles)
- [ ] ⬜ Container and corpse locks: one player at a time
- [ ] 🧪 Doors, fridges and lids open and close for everyone (PR 3)
- [ ] 🧪 Magazines and bobbleheads shared by the whole party, late joiners too (PR 2; the design table puts this in Phase 3); the world copy someone picked up is switched off in every game, an extra copy picked up anyway is taken back (protocol 26)
- [x] ✅ Weather from the host
- [ ] 🧪 Time of day from the host: hour, date and days passed, sent at once when the host's clock jumps (PR 84)

### Dying and healing

- [x] ✅ Downed instead of dead, for every player including the host
- [x] ✅ Stimpak revive of a downed partner (key H)
- [x] ✅ Give up while down (hold H) and respawn at the nearest owned settlement
- [ ] 🧪 Revive and respawn stand you up at once instead of after 12 seconds
- [ ] 🧪 Party wipe: everyone respawns at the nearest owned settlement and drops some caps
- [ ] 🔨 Healing a teammate: the stimpak (key H on a hurt partner) is built; RadAway is not

### Nothing pauses

- [ ] 🧪 Escape menu, Pip-Boy and other menus keep the world running (PR 8)
- [ ] ⬜ Alt-tab and loading screens don't pause the session
- [ ] 🔨 No slow motion: VATS, Jet, Overdrive and kill cams (VATS and its kill cams built in PR 27; Jet and other slow-time chems don't slow time in a session, clock held at x1, built, untested: `fx:` log lines; Overdrive not yet)

---

## Phase 2: A real session 🔨

**Delivers:** four players, splitting up, fast travel together, reconnecting.
**Gate:** a 2-hour, 4-player session survives one forced disconnect.

### Session and players

- [ ] ⬜ Four players
- [ ] 🧪 Reconnect after a disconnect: a guest that loses the host gets back in by itself as the same player and is told only what it missed; a guest whose game crashed gets its old place back when it joins again; INI `rejoin_seconds` (protocol 33)
- [ ] ⬜ Join-in-progress catch-up for late joiners
- [ ] 🧪 Drop-in, drop-out guest saves: the mod writes co-op saves during and after a session, a guest's with the host's; joining tells whether the loaded save has played with this host (the character file that works with any world waits for the save transfer)
- [ ] ⬜ Kick, ban and invite-only lobby
- [ ] ⬜ Player profile: level, SPECIAL, perks
- [ ] ⬜ Party frames: downed, activity, distance
- [ ] ⬜ Chat channels: party, proximity, system
- [ ] ⬜ Proximity and party voice chat (Steam)
- [ ] ⬜ Settings menu: keybinds, nameplates, voice, UI scale
- [ ] 🔨 One-click crash report (the report bundle exists; the button and bug page don't)
- [ ] ⬜ First-time setup guide in the F6 window
- [ ] ⬜ Kill feed and combat log

### World and travel

- [ ] ⬜ Areas only a guest has loaded: the guest runs those actors, the host referees
- [ ] ⬜ Splitting up: one shared copy of every interior
- [ ] ⬜ NPC ownership handoff for split-up players
- [ ] ⬜ Party fast travel with a ready check (not on Survival)
- [ ] ⬜ Shared map discovery and fast travel points
- [ ] 🔨 Shared map markers and pings, ping wheel: found places and fast travel unlocks are shared, late joiners included (PR 84, untested). Pings built, untested (`pings`, key G, protocol 33): a marker on the spot or the enemy under the crosshair, shown on every player's screen for `ping_seconds` with who set it and the distance, at the screen's edge when off screen; an enemy's marker follows it. Not yet: a ping wheel, pings on the compass and the Pip-Boy map, one colour per player
- [ ] ⬜ Teleport to party (cooldown; not in combat or Survival)
- [ ] 🧪 Exact time and weather for everyone (one clock, one sky): whole calendar from the host; a harmful or out-of-region host weather is not forced on a guest (PR 84)
- [ ] 🧪 Party sleep and wait: lying in a bed is the yes; the first sleeper's hours pass once everyone has slept or waited, two-minute limit, INI `party_sleep` (PR 84)
- [ ] 🧪 Quest stage and objective mirroring: a stage, objective or completion in any player's game is done in every game, and each game pays its own player the quest's XP and rewards; late joiners catch up (PR 28); no longer lost while a game is paused in the Pip-Boy or loading (quest, item and world events are never dropped from the game-thread queue); what a talk hands one player (Preston's caps and fusion cells in Concord) is given to every player
- [ ] 🧪 Synced radio: same song at the same moment: host picks each radio line, guests play it and start the scene over to be in step (PR 33, protocol 24); only stations someone hears are synced, no more restarting unheard stations or cutting songs (protocol 25)

### Combat and effects

- [ ] 🧪 Enemy scaling with party size (Diablo style): each extra player near a fight gives enemies 60% more health, 10% more damage and 25% more legendary chance; the host's `enemy_scaling` decides (off, normal, hard)
- [ ] ⬜ Assist XP and kill credit
- [ ] ⬜ Fair per-player XP and level curve
- [ ] 🔨 Friendly fire toggle (host). Players can't hurt each other or stand-ins with friendly_fire = 0: party bullets land on nothing, other hits are given back (this branch); the toggle is still an INI key, not a host setting
- [ ] ⬜ Legendary drops rolled for each player
- [ ] 🔨 Synced weapon effects, limb damage and ragdolls (protocol 34, `combat fx:` and `status:` log lines). Built, untested: what a player's hit sets off shows in every game (explosive bullets and missiles go off at the same place for show, burning, freezing and bleeding show on the target, the host casts the harmless ones for real: `sync_weapon_fx`); a player that is staggered or knocked off its feet staggers or falls on every PC (`sync_stagger`, `sync_knockdown`); each player's crippled limbs, radiation, addictions and illnesses are on its stand-in and nameplate (`sync_status`); Bloody Mess bursts the body in every game, Idiot Savant (rank 3) and the Mysterious Stranger are announced (`sync_perk_fx`); the host's stand-in of a player holds its damage, Ricochet and Sneak perks (`status_perks`). Not yet: a stand-in's limb crippled by the host's enemies crippling its player; which way a knocked-down player was thrown; Idiot Savant ranks 1 and 2; other players seeing a guest's Mysterious Stranger himself; effects from enchantments (not spells) cast for real on the host
- [ ] 🧪 Placed mines, tripwires, traps and turrets (protocol 32, `switches:` log lines): a mine of the world picked up in one game is gone in every game, one that goes off goes off everywhere (`sync_mines`); a tripwire, pressure plate or other trap piece a player disarms is disarmed in every game by that player's stand-in (`sync_uses`); a turret or robot switched off, set to attack everyone or self-destructed at a terminal is so in every game (`sync_actor_switches`). Built, untested. Not yet: a trap going off in one game only when the games disagree about who stepped on it; faction changes of a hacked robot
- [ ] 🔨 Active effects: chems, poison, fire, radiation on every actor (a stand-in takes the chems, drinks and food its player took, and carries its player's Pip-Boy light; limbs shot off an actor come off in every game: built, untested, `fx:` and `gore:` log lines; poison, fire and radiation not yet)
- [ ] ⬜ Chems, food and water used on a teammate
- [ ] 🧪 Crime, bounties and hostility: a bounty any player earns, a faction that turns on the players and factions a quest sets at war are the same in every game; the host's game decides how things stand at the start (`sync_crimes`, protocol 32). Built, untested. Not yet: which factions each player's character is a member of
- [ ] 🔨 Cell resets and respawn timers on the host's clock: each area's refill clocks and the "Cleared" marks are the host's (`zone_timers`, `sync_cleared`; built, untested). Missing: single cells outside any encounter zone, corpse cleanup

### Objects and furniture

- [x] ✅ Physics objects (moved up into Phase 1, see above)
- [ ] 🧪 Destructibles: burning and exploding barrels and cars (PR 9)
- [ ] 🧪 Crafting stations, chairs and beds: one player at a time, stand-ins use them too (PR 10)
- [ ] 🧪 The host's NPCs at chairs, beds, guard posts and stations: guests put their copies into the same furniture (PR 59)
- [ ] 🧪 Activators: switches, buttons, levers and valves a player uses are used in every game by that player's stand-in (`sync_uses`, protocol 32). Built, untested
- [ ] 🧪 Locks: one opened in any game (terminal, lockpick, key, quest) is open in every game (PR 66)
- [ ] 🧪 Terminals: what a terminal (or a script) switches on or off in one game (laser grid, force field, light) is on or off in every game (`sync_fixtures`), its turrets and robots too (`sync_actor_switches`); locks and doors it opens were already shared. Built, untested. Not yet: removed objects
- [ ] ⬜ Busy indicator for pickpocketing, hacking and lockpicking
- [ ] 🔨 Player-to-player trading: built, untested (`trade`, key J near a player or TRADE in the F6 window, protocol 33): a window where both put items and caps on the table; the host keeps the table, a changed offer clears both "ready", and nothing moves until both are ready. Weapons and armour keep their parts and legendary effect. Not yet: opening it by activating the teammate, keys and holotapes, a renamed item's name
- [ ] 🧪 Power armor basics: getting in and out, suit shown on the stand-in, one player per suit (PR 44)

---

## Phase 3: Play the story ⬜

**Delivers:** quests, dialogue and companions shared by the party.
**Gate:** the group completes the main quest through Diamond City without console commands.

- [ ] 🔨 Host quest sync, guests credited for quest objectives: stages, objectives, completions and rewards shared (PR 28); still missing: reward only for players nearby, quest failure, holding guests' own quest scripts
- [ ] 🔨 Talks shared (`sync_talks`, protocol 32): the others are told who talks to which NPC (a line on screen), that NPC can't be talked to by anyone else meanwhile (`talk_lock`), the host keeps it standing while a guest talks to it (`talk_hold`), and global variables a talk sets are set in every game (`talk_world_values`). Built, untested
- [ ] 🔨 Scripted scenes follow the host (`sync_scenes`, protocol 32): a scene the host's game starts that a guest's did not start by itself is started there; one the host has ended is ended on a guest after `scene_stop_after` seconds. Radio, talks with a player and random encounters left out. Built, untested
- [ ] 🔨 Party vote on story choices that shut a faction out (host breaks a tie, 60 s, `party_vote`): six base-game choices held until the party has voted; untested in game, DLC endings not listed
- [ ] ⬜ NPC voice lines heard by nearby players
- [ ] ⬜ Shared quest log: partners' tracked quests and markers, quest-item carrier
- [ ] ⬜ Shared kill credit for quests and bounties
- [ ] ⬜ Scripted scenes: offer to teleport to the player who was moved
- [ ] ⬜ Companions: host only, off by default; companion commands for the owner
- [ ] 🧪 Companions shared with guests (protocol 34, `allies:` log lines, `companion_share`): a guest next to the host's companion presses K to have it follow them (again to send it back) and L to open what it carries; what is moved goes to the host's companion. Built, untested. Not yet: what the guest has it equip, following a guest into a place the host is not in
- [ ] 🧪 Calmed and incited creatures (Wasteland Whisperer, Animal Friend, Intimidation; `sync_allies`): the spell one player puts on an enemy is put on everyone's copy, so the host's game calms it. Built, untested. Not yet: the orders of the perks' third rank (attack that, go there)
- [ ] 🧪 Essential and protected NPCs (`sync_essential`): who can't die is the host's word, guests' copies are made the same. Built, untested
- [ ] 🧪 Called-in help (`sync_calls`): a flare, artillery smoke or a synth relay grenade is set off by the host's game only, which runs who comes; a vertibird signal only by the caller's own game. Built, untested. Not yet: the others seeing a guest's vertibird
- [ ] 🔨 Companion affinity: the host's companions' affinity is set in every guest's game, with "liked that" shown there; built, untested. A guest's own deeds don't move it yet
- [ ] 🔨 Shared faction reputation: faction standing is shared (`sync_crimes`)
- [ ] 🧪 Simultaneous vendor trading, synced vendor stock and caps: each buy and sale is done to the vendor's chest in every game, and the host's chest is the truth, restocks included (`sync_vendors`). Built, untested. Not yet: vendors whose shop was assigned while playing (settlement stores), a barter screen that is already open does not refresh when someone else buys, legendary effects on sold items
- [ ] ⬜ Full Survival rules and Survival alerts on party frames
- [ ] ⬜ Radiation, chems and addictions on party frames
- [ ] 🔨 Holotape and terminal sharing (holotapes and notes: whoever finds one, every player gets a copy, late joiners too; a voice holotape one player plays also plays for the players nearby: built, untested, `papers:` log lines; terminals not yet)
- [ ] ⬜ Controller support for the co-op window

---

## Phase 4: Fallout-specific systems 🔨

**Delivers:** the big Fallout systems, and a public release.
**Gate:** public beta on Nexus Mods.

- [ ] 🔨 Co-op VATS without slow motion (Fallout 76 style): step 1 built, untested (PR 27): no slowdown while picking targets, full damage taken in VATS, game clock held at x1 during shot playback, `vats:` log probe. Step 2 built, untested: while the shots play the view stays the player's own instead of the cinematic camera and kill cam (`vats_no_cinematic`). Still to do: firing on the trigger yourself while locked on (the game still plays the queued shots); AP drain while locked on
- [ ] 🔨 Shared settlements and Workshop mode: building, moving, scrapping and storing shared, host's settlement as the truth, guest building pays from the host's workbench; built, untested. Wires, switches, a guest's turrets and counting a guest's objects in the host's settlement are built, untested. Still to do: power through snapped connectors without a wire, shared build limit
- [ ] 🔨 Settlement simulation: the host's ratings (people, food, water, power, defence, beds, happiness) and ownership shown in every game, settler jobs with the host's game deciding; built, untested. Still to do: supply lines on a guest's map, ratings of settlements nobody stands in
- [ ] 🔨 Settlement attacks and Minutemen radiant quests rolled by the host's game only, an attack started at the same settlement in a guest's game; built, untested
- [ ] 🔨 Crafting shared (`sync_crafting`, protocol 32): what a player makes or modifies at a station is told to the others; a guest's crafting takes its components out of the host's workbench (`workshop_materials`). Built, untested
- [ ] ⬜ Party stash: a supply crate in every owned settlement
- [ ] 🧪 DLC: Far Harbor and Nuka-World as regions of their own (respawn there, DLC settlements, party frame says where a partner is), Automatron robot parts on guests' copies, players with different DLC (see [DLC.md](DLC.md))
- [ ] 🔨 Power armor: damage, fusion cores, paint and mods (fusion core charge on the nameplate with low-core lines, broken pieces come off the stand-in, jetpack thrust sound at the stand-in: built, untested, `suit:` log lines; the core left in a parked frame, piece damage before it breaks, paint and mods not yet)
- [ ] ⬜ Shared Vertibird and vehicle rides (one on the minigun)
- [ ] ⬜ Co-op perk tab
- [ ] ⬜ Party achievements and session summary
- [ ] 🧪 Host migration: when the host leaves or vanishes, the guest who has been in the session longest hosts it from there, everyone keeps their player id, the others move over by themselves; INI `host_handover`, `handover_wait_seconds` (protocol 33; moved up from Phase 4). Party leader transfer is not built
- [ ] ⬜ API for other mods to sync their data
- [ ] ⬜ Campaign handoff to another player
- [ ] ⬜ Direct-IP mode for GOG and LAN

---

## Not planned

Declined by Nick, so not on any list: loot rules, emotes, spectating, dialogue spectating, shared perk
effects, carrying a downed player, photo mode, a caps split, a Survival parts toggle. Purely visual
details (blood decals, bullet holes, shell casings, ambient sound) are not synced on purpose.
