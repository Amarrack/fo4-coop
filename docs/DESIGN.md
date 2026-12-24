# Fallout 4 Co-op Mod: Architecture and Design

> Copied from the working design doc on Dec 20, 2026. Copy it here again after big changes. What is built and what is left is tracked in [ROADMAP.md](ROADMAP.md).

Dec 13, 2026 · @Nick

## Summary and feasibility

A 2 to 4 player co-op mod for Fallout 4 on PC is feasible, but only as a "host's world, everyone visits" design where one game is the source of truth and the others mirror it. Full parity with single player (every quest, VATS, settlements, companions) is a multi-year effort; a playable MVP where friends explore, fight and loot together is a realistic first target of roughly 3 to 6 months for one or two experienced C++ reverse-engineering developers.

The biggest finding from research: as of December 2026 an open-source mod, F4Multiplayer, already ships 4-player co-op over Steam invites on the current game version (1.11.240). That sets the bar and gives us a choice: build our own original mod, or contribute to that one. This design is original either way and copies no other project's code.

The plan in one line: an F4SE plugin built on CommonLibF4, a host-authoritative session over Steam networking with in-game invites, actor ownership split per player, and a staged roadmap that ships movement and combat first and leaves quests, VATS and workshops for later phases.

## Prior art and current state

Fallout 4 has no official multiplayer, and every working attempt is a PC-only F4SE plugin pinned to one exact game version. Several projects are active in late 2026; none is stable.

| Project | State (Dec 2026) | Approach | What it proves |
| --- | --- | --- | --- |
| [F4Multiplayer](https://github.com/Jolley71717/F4Multiplayer) | Alpha, GPL-3.0, on Nexus since Oct 2026, v0.10 in Oct 2026 ([GameTree](https://gametree.me/blog/fallout-4-multiplayer-mod/)) | F4SE + CommonLibF4, ENet, calls the game's own steam\_api64.dll for invites, standalone server exe | 4 players, shared NPC AI, synced loot, doors and side quests are achievable on 1.11.240. Faces, workshop and radiant quests not done |
| [Commonwealth Online](https://www.nexusmods.com/fallout4/mods/107542) | v2.2.4, updated 12 Nov 2026 | Dedicated community servers, separate characters, server browser | Movement, appearance and time/weather sync are solid; quests, inventory and world state are not synced |
| FathersFallout ([CoOp:Anything](https://coopanything.app/games/fallout-4/)) | Alpha v0.28, 8 Nov 2026 | Launcher + F4SE plugins, Steam or IP join on GOG | Host's world with shared NPCs, quests and loot is the pattern people converge on |
| Fallout Together (Tilted Phoques) | Never released; stalled | Port of the Skyrim Together engine ([TiltedEvolution](https://awesome.ecosyste.ms/projects/github.com%2Ftiltedphoques%2FTiltedEvolution), last push May 2024) | Even a team that shipped Skyrim co-op did not finish Fallout 4 |
| F4MP (original) | Abandoned 2021 | Early F4SE plugin | Volunteer burnout is the main killer of these projects |

What this means for us:

- The architecture pattern is settled: script-extender plugin, one authoritative host, per-actor ownership, Steam for friends and NAT traversal.
- The current runtime is 1.11.240 with F4SE 0.7.9 and Address Library. The November 2025 Anniversary Update broke every DLL mod for about a week ([Nexus](https://www.nexusmods.com/solarpunk/news/15400)); any future patch will do the same.
- Fallout-specific hard parts (VATS, workshop, power armor, companions) are still unsolved everywhere. That is where an original project could actually add value.

## Goals and non-goals

**Goals**

- 2 to 4 players in the host's Commonwealth, each with their own character, SPECIAL, perks and inventory.
- Installs like any F4SE mod: one archive through Mod Organizer 2 or Vortex, no extra launcher, no port forwarding.
- Join friends from inside the game: an in-game Co-op menu plus Steam "Join Game" and invites.
- Shared combat against the same enemies, shared world changes (doors, containers, deaths), and the host's quest progress visible to everyone.
- Guests keep their character between sessions, stored separately from their single-player saves.
- Graceful failure: a crash or disconnect drops one guest, never corrupts the host's save.

**Non-goals (for v1)**

- Consoles, Game Pass and crossplay. They cannot load F4SE plugins.
- More than 4 players, dedicated 24/7 servers, PvP balance.
- Each guest progressing their own copy of the main quest in the host's world.
- Arbitrary load orders. v1 requires host and guests to run the same plugin list, checked on join.
- Supporting old runtimes (1.10.163, 1.10.984). One runtime at a time, starting with 1.11.240.
- GOG on day one. It lacks Steam networking, so it needs the direct-IP fallback that comes in a later phase.

## Install flow and in-game connection

Installing takes three prerequisites and one mod archive; connecting takes a Steam invite or two clicks in a Co-op menu, with no IP addresses or port forwarding.

**Install (player view)**

1. Install [F4SE](https://f4se.silverlock.org/) and Address Library for F4SE Plugins (most modded setups already have both).
2. Install the mod archive with Mod Organizer 2 or Vortex. It contains `F4SE/Plugins/WastelandParty.dll` (working name), a small `WastelandParty.esl` for the menu, ghost actor base form and quest hooks, a `.ba2` with the Scaleform menu, and a default `WastelandParty.ini`.
3. Launch through F4SE as usual. On the main menu a banner confirms the mod loaded and the game version matches; on a mismatch it says which version is needed instead of crashing.

**Hosting**

1. Load any save. Open the Pip-Boy or pause menu and pick **Co-op**.
2. Choose **Host session**: friends-only, invite-only or password. The plugin creates a Steam lobby and shows the party panel.
3. Invite from the panel (lists Steam friends who own the mod) or from the Steam overlay.

**Joining**

1. Accept the Steam invite, or use **Join Game** on the friend in the Steam friends list, or open Co-op > **Browse friends' sessions** from the main menu.
2. The mod compares game version, mod version and a hash of the load order. A different game or mod version stops the join. A different mod list shows a warning that names the plugins that differ, before the guest joins.
3. The guest picks a co-op character (or creates one through a short Vault 111 exit sequence), then loads into the host's world next to the host.

**Main menu Co-op screen**

A **Co-op** entry is added to the main menu, next to Continue and New. It opens one screen with three parts:

1. **Host:** pick a save, choose friends-only, invite-only or password, and load in with the lobby already open.
2. **Friends playing now:** a list of Steam friends who are hosting a session, with their location and player count (for example "Nick, Diamond City, 2/4"). Click Join.
3. **Join by IP:** an address box for GOG, LAN or anyone without Steam. This path needs the host to forward UDP port 27015.

Steam invites and "Join Game" in the Steam friends list land on the same screen, so all three ways end in the same join check and character setup.

**How the connection works: no port forwarding on Steam**

- The host creates a Steam lobby; its ID is what friends see and join. No IP address is ever shown or typed.
- Game traffic goes over Steam Networking Sockets. Steam tries a direct connection with NAT punch-through first, and when that fails it relays the traffic through Valve's relay network, so nobody has to open ports on their router. Steam also hides each player's IP from the others.
- Steam picks the route automatically; relayed traffic adds a little latency (usually tens of milliseconds), which the interpolation already absorbs.
- Direct IP over ENet stays as the fallback for GOG and LAN, and is what the Phase 0 build uses today.
- To check in Phase 1: whether the steam\_api64.dll that ships with Fallout 4 1.11.240 is new enough to expose Steam Networking Sockets. If it is not, we load the interfaces from the running Steam client instead of the game's DLL.

**In session**

- Party HUD: names, health bars, distance and compass markers for each player.
- Text chat on a hotkey; voice through Steam or Discord rather than our own.
- Host controls: kick, lock lobby, toggle friendly fire, choose quest sharing mode.
- Leaving saves the guest's character locally and returns them to the main menu.

**Look of the co-op screens.** The Co-op window (F6) and party frames are drawn by the mod in the Pip-Boy style: the player's own HUD colour, a dark phosphor panel with scanlines, highlight-bar buttons and segmented bars, using a Windows font close to the game's. No Bethesda files are shipped. A later option is a fully native menu built in the game's own Scaleform UI (a custom .swf opened like the Pip-Boy), which would use the game's real fonts and controller navigation.

## System architecture and tech stack

Every player runs the same DLL; the host's copy additionally runs the session authority in-process, so there is no separate server to install. The plugin splits into a game-facing half that hooks the engine and a game-agnostic half that handles networking and state, so the networking core can be unit-tested without launching Fallout 4.

*Diagram: Every player runs the same DLL; the host also runs the authority (runtime architecture · host and guests over Steam)*

Guests never talk to each other directly: every message goes through the host's authority, which keeps one consistent world.

| Layer | Choice | Why |
| --- | --- | --- |
| Loader | F4SE plugin DLL | Standard, installs through any mod manager |
| Engine bindings | CommonLibF4 + Address Library | Typed access to game classes; addresses survive patches via ID database |
| Hooks | Trampoline hooks from CommonLibF4, plus Papyrus native functions and event sinks | Engine events (hit, death, container change, cell load) without patching game files |
| Transport | Steam Networking Sockets via the game's own steam\_api64.dll, ENet over UDP as the direct-IP fallback | Steam gives free NAT punch-through and relays; ENet covers GOG and LAN |
| Lobby and invites | ISteamMatchmaking lobbies + rich presence "Join Game" | In-game invites without our own servers |
| Serialization | Hand-written bit-packed messages with a schema version byte | Small, fast, no codegen dependency |
| Game UI | Scaleform (Flash) menu registered through F4SE | Matches the game's own menus; works with controller |
| Build | C++23, CMake + vcpkg (or xmake), MSVC; GitHub Actions for CI | Matches the CommonLibF4 ecosystem |
| Test harness | Headless bot client that speaks the protocol; replay files of captured sessions | Lets us test sync without four PCs |

Modules inside the DLL: **Session** (lobby, join handshake, heartbeats), **Replication** (entity registry, ownership, snapshots and deltas), **Game Adapter** (reads and writes actors, inventories, references, quest stages), **Puppet** (spawns and drives remote player avatars), **UI** (menus, HUD, chat) and **Persistence** (guest character files).

## Networking model

The host is the authority for the world; each player is the authority for their own body. Fallout 4 was never built to have its simulation run twice, so the rule is: every piece of state has exactly one owner, the owner simulates it, and everyone else receives it and plays it back.

**Ownership rules**

- **Player avatars:** owned by that player's client. Sent at 20 to 30 Hz: position, rotation, velocity, animation graph variables, equipped items, power armor state. Others see a puppet actor (a hidden ghost NPC base form) interpolated about 100 ms behind.
- **NPCs and creatures:** owned by the host by default. When a guest is far from the host (different cell or more than about 4,000 units), ownership of the actors near the guest transfers to that guest so their AI runs locally with no lag. The host can always revoke ownership.
- **World references (doors, containers, terminals, items on the ground):** host-authoritative. Clients send requests ("open this door", "take 3 stimpaks from this container") and apply the result only after the host confirms.
- **Quest state, globals, time and weather:** host only, broadcast as events.

| System | Authority | How it syncs | Phase |
| --- | --- | --- | --- |
| Player movement and animation | Each player | Unreliable snapshots, interpolation, extrapolation up to 200 ms | MVP |
| Equipment and appearance | Each player | Reliable event on change; face data sent once on join | MVP (faces in 2) |
| NPC movement and AI | Host, or the nearest guest after handoff | Owner sends snapshots; non-owners keep the actor with AI disabled and drive it from snapshots | MVP |
| Combat damage | Attacker proposes, target's owner validates | Hit event (attacker, target, weapon, limb, damage) applied by the target's owner, which broadcasts the resulting health | MVP |
| Deaths and loot | Owner of the dying actor | Death event, then the corpse becomes a host-owned container | MVP |
| Containers and pickups | Host | Request then confirm; first confirmed request wins | MVP |
| Doors, locks, terminals | Host | Request then confirm; lockpick and hacking minigames run locally, result sent | MVP |
| Cells and loading | Each client loads its own cells | Players in different interiors are fine; a guest alone in an interior owns that cell's actors | MVP (partial) |
| Inventory and XP | Each player for their own | Kill XP shared within range; caps and items stay personal | MVP |
| Saves | Host saves the world; guests save their character | Guest file stores SPECIAL, perks, level, inventory, appearance; never written into the host's save | MVP |
| Time, weather, sleep | Host | Broadcast; sleep needs every player in a bed, wait every player seated | 2 |
| Fast travel | Host-led | Any player proposes it; after a ready check the whole party travels together. Not on Survival | 2 |
| Quests | Host | Stage changes, objectives and dialogue outcomes broadcast; guests trigger stages only through host-approved events | 3 |
| Dialogue | Host's quests, any player can talk | Whoever opens dialogue holds the conversation; choices go to the host, others see subtitles | 3 |
| Companions | Host's companion only | Off by default; the host may enable one for quests that need it; guests never recruit | 3 |
| VATS | Local, world slowdown disabled | Fallout 76 style: no slow motion, lock-on with per-limb hit chance, AP drains while locked | 4 |
| Workshops and settlements | Host | Each placement is a reliable event with form ID, position and rotation | 4 |

**Bandwidth budget (estimate):** about 40 bytes per actor per snapshot after quantization. Four players plus 40 active NPCs at 20 Hz is roughly 35 KB/s out of the host, well inside Steam relay limits.

**Identity:** every replicated object gets a session ID mapped to its form ID. References created at runtime (dropped items, spawned enemies) get host-assigned IDs so all clients agree on them.

## Sync coverage

Nick's priority (Dec 14): almost everything should be synced, so the host and every guest see the same world. This section lists every kind of game state, who owns it, the phase it is synced in, and whether the doc already covered it. The audit on Dec 14 found the gaps marked New; they are added to the roadmap and the feature table.

**The ground rule: a guest's game must not run the shared world.** Each guest runs a full copy of Fallout 4, which will happily spawn its own raiders, roll its own loot, run its own quest scripts and move its own NPCs. If those run, the two worlds drift apart however well everything else is synced. So for anything the host owns, the guest's game is put in playback mode: local AI off, local spawns and random encounters off, quest scripts for shared quests held, and loot rolls replaced by the host's results. This was implied by the ownership rules but never stated as a task. It is now Phase 1 work, because every other sync item depends on it.

| Area | What has to match | Owner | Phase | Status |
| --- | --- | --- | --- | --- |
| Guest world suppression | Guest AI, spawns, random encounters, quest scripts and loot rolls stay off for host-owned things | Host | 1 | New |
| Identity and missing forms | Session ID for every shared object; a form a guest's game lacks is skipped and logged, not guessed | Host | 1 | Partly in doc |
| Player movement and animation | Position, heading, speed, animation graph, sneak, jumping, swimming | Each player | 1 | In doc, built |
| Player looks and gear | Face, body, worn gear, weapon and its mods, live changes | Each player | 1 | In doc, gear built |
| Weapon fire | Shot events so others see and hear muzzle flash, tracers, reloads and melee swings | Each player | 1 | New |
| Grenades and explosions | Thrown grenades, molotovs, missiles and Fat Man shots, and the explosion each one causes | Thrower's owner | 1 | New (raised from 2) |
| Combat damage and death | Hits, limb damage, health, death, corpse as a host container | Target's owner | 1 | In doc |
| NPC combat state | Hostility, who each enemy targets (aggro), stagger, knockdown, crippled limbs, fleeing | Host or owning guest | 1 | Aggro in doc; rest New |
| NPC movement and AI | Position, animation, furniture use, idles | Host or owning guest | 1 | In doc |
| Randomness | Container loot, leveled and legendary spawns, encounter zone levels, legendary drops | Host rolls, guests receive | 1 | New |
| Containers, pickups, doors | Contents, taken items, open or closed, locked or not | Host | 1 | In doc |
| Time and weather, basic | Game hour, day, timescale, current weather sent every few seconds | Host | 1 | New (raised; exact sync stays 2) |
| Desync detector | Host sends small checksums of nearby actors and objects; drift is corrected and logged | Host | 1 | New (raised from 2) |
| Difficulty and Survival rules | Host's difficulty applied and locked | Host | 1 | In doc |
| Time and weather, exact | One clock, one sky: interiors, radstorms, sleep and wait skips | Host | 2 | In doc |
| Active effects | Chems, poison, fire, radiation and buffs on players and NPCs, shown on party frames | Effect target's owner | 2 | New |
| Time-slowing effects | Jet, Overdrive and kill cams slow only the local view or become a speed buff, never the shared clock | Local | 2 | New |
| Placed mines and traps | Mines, tripwires, bear traps, turrets | Host | 2 | In doc (list Dec 14) |
| Activators | Switches, buttons, elevators, lights, alarms, generators | Host | 2 | New |
| Terminals, locks, removed objects | Terminal actions, unlocked state, destroyed or removed objects | Host | 2 | In doc |
| Physics objects and destructibles | Where knocked-over items come to rest; cars and objects that explode or break | Host | 2 | New |
| Crime and hostility | Stealing, trespassing, assault and murder by a guest make the same NPCs hostile for everyone; bounties | Host | 2 | New |
| Cell resets and cleanup | Respawn timers, corpse cleanup and cell resets run on the host's clock only | Host | 2 | New |
| Player profile | Level, SPECIAL and perks, sent on join and on change, for scaling and party frames | Each player | 2 | New |
| Map discovery and markers | Discovered locations, fast travel points, custom markers, pings | Host | 2 | In doc |
| Fast travel and loading | Party fast travel after a ready check; each client loads its own cells | Host | 2 | In doc |
| Quest stages and objectives | Guests' quest logs mirror the host's stages and objectives | Host | 2 | New (raised from 3; dialogue stays 3) |
| Dialogue and NPC voices | Who holds the conversation, choices, subtitles, and the NPC's spoken line heard by nearby players | Host | 3 | Voice audio New |
| Companions and reputation | Host's companion, shared affinity and faction standing | Host | 3 | In doc |
| Vendors | Stock and caps the same for everyone | Host | 3 | In doc (list Dec 14) |
| Radio and holotapes | Same station at the same point; shared holotapes | Host | 3 | In doc (list Dec 14) |
| Power armor | Entering, frames parked in the world, damage, paint, fusion cores | Wearer, then host when parked | 4 | In doc |
| Settlements | Placements, settlers and jobs, happiness, supply lines, production, power and wiring, attacks | Host | 4 | Placements and attacks in doc; rest New |
| Purely visual | Blood decals, bullet holes, shell casings, ambient sound | Local | Never | Not synced on purpose: no gameplay effect |

**Gaps the audit added**

- **Guest world suppression.** The guest's own AI, spawns, random encounters, quest scripts and loot rolls are switched off for host-owned things (Phase 1).
- **Host-rolled randomness.** Container loot, leveled and legendary spawns, and drops are rolled once by the host, so a container or an enemy is never different on two screens (Phase 1). The one exception by design is the legendary item from a legendary enemy: the host rolls one for each player (see Bosses and legendaries).
- **Weapon fire events.** Damage was synced, but the shot itself was not, so a guest would see other players hit things without seeing them shoot (Phase 1).
- **NPC combat state.** Hostility, stagger, knockdown, crippled limbs and fleeing are owned by the NPC's owner and sent with its health (Phase 1).
- **Active effects.** Chems, poison, fire and radiation on every actor (Phase 2).
- **Time-slowing effects.** Jet, Overdrive and kill cams must never slow the shared clock; this also follows from the no-pause rule (Phase 2).
- **Activators.** Switches, buttons, elevators, lights and alarms (Phase 2).
- **Physics objects and destructibles** (Phase 2).
- **Crime and hostility from guest actions,** and bounties (Phase 2).
- **Cell resets, respawn timers and corpse cleanup** run only on the host's clock (Phase 2).
- **Player profile** for scaling and party frames (Phase 2).
- **NPC voice lines** heard by players standing nearby during someone else's conversation (Phase 3).
- **Settlement simulation:** settlers and jobs, happiness, supply lines, production, power and wiring (Phase 4).

**Raised in priority:** basic time and weather broadcast, the desync detector, and grenades and explosions move into Phase 1. Quest stage mirroring moves from Phase 3 to Phase 2, so guests' quest logs match the host before full dialogue sync. Exact time and weather and the sleep vote stay in Phase 2.

### Joining: the guest loads the host's world

Decided Dec 14 (Nick): when a guest joins, the host's game sends its save, so the guest's world starts out exactly like the host's: the same dead raiders, cleared buildings, opened doors, quest stages and settlements.

1. **Host saves.** On join, the host's game writes a co-op save to its own folder. The stand-ins and every session-only change are taken out first (see save hygiene below). Expect a hitch of a second or two on the host.
2. **Transfer.** The save goes to the guest in chunks over the session's reliable channel (Steam relay or direct IP), with a progress bar on both screens. A typical save is 10 to 30 MB, so expect roughly 10 to 60 seconds, depending on the host's upload speed.
3. **Guest loads it.** The guest's game loads it from a separate co-op folder, never from or into their normal saves.
4. **Character transplant.** Right after the load, the plugin swaps the host's character in that save for the guest's own co-op character: SPECIAL, perks, level, XP, inventory, caps, face and body, from the guest's character file. Host-only state is cleared: the host's companion, the host's own quest items and the host's position.
5. **Catch-up.** Everything that changed on the host during the transfer was recorded and is replayed, then the guest appears next to the party.

The save only loads cleanly if the guest has the same mods as the host. The join screen checks this: it compares the two mod lists before the guest joins and warns about any difference (picked by Nick on Dec 15). The warning names each plugin that is missing, extra, a different version or in a different position. The guest can fix their list or join anyway; joining anyway is logged on both PCs, because a different list can show wrong items or desync the game. A different game version or WastelandParty version still stops the join. Phase 1.

**Save hygiene on the host.** Before any save during a session, stand-ins are removed and session-only flags (AI off, menu flags, forced difficulty) are restored, then put back after the save. Gate test: a save made during a session loads normally with the mod uninstalled.

Phase 1. It replaces "guests keep their own world" and is what makes join-in-progress work.

#### Saves as built today

The save transfer above is not built. Today every player runs their own game with their own save, and the session keeps the worlds alike while it runs. What a guest earns (gear, XP, caps, quest progress) is in the guest's own game, so it lasts only if that game is saved. Until the transfer exists, this is what keeps progress and saves safe:

- **Co-op saves.** During a session the mod saves each player's game itself, under names of its own (`Coop_<host>_<player>_<number>_1` and `..._2`, written in turn so a crash during one leaves the other). It saves after 10 minutes without any save, on a guest's PC whenever the host's game saves (so the host's world and the guest's character are from the same moment), and once more when the session is over, after the stand-ins are gone. The Co-op window shows the last one and has a SAVE NOW button. To carry on next time, a guest loads their newest `Coop_` save and joins.
- **Copies of the rotating saves.** When a session starts, the quicksave, the autosaves and the exit save are copied to `Documents\My Games\Fallout4\F4SE\WastelandParty\save-backups\before-<time>` (the newest three sets are kept). A session's own quicksave or autosave overwrites those slots; the copies are how to get the earlier ones back.
- **Which co-op game a save belongs to.** The first time a save hosts, it gets a number (its "campaign") that every later save of that playthrough carries, and a guest's save remembers the campaign it last joined. On joining, the guest is told what joining means for the save that is loaded: carrying on with this host, a first session, or a save that belongs to another host's game or hosts one of its own (joining with it mixes two worlds), with the name of the save last used with this host.
- **Saves made during a session** are noted as such. They still hold the other players' stand-ins; those are removed right after such a save is loaded. Taking them out before the save is written is not built.

### Areas only one player has loaded

Nick asked whether the host can be in charge of an area by loading the area a guest is in. **It can't, but the host can still be in charge of what happens there.** Fallout 4 only runs the world right around the player: a small grid of outdoor cells, or the one interior the player is in. It has no way to run a second, distant place at the same time, and forcing it to load more cells (a larger uGridsToLoad) slows it down and makes it unstable, without helping interiors at all. Every multiplayer mod for Bethesda games runs into the same limit.

The plan has two parts:

- **The host is the referee and keeps the record.** The host's game keeps the ledger of the whole world for everyone: what is dead, looted, opened or unlocked; quest stages; and every random roll (loot, leveled and legendary enemies). It can roll a container's loot or a spawn's level from the game's data without that area being loaded. So when a guest opens a crate in a building the host has never entered, the guest's game asks, the host decides, and the answer is the same one the host would get later.
- **Whoever is there runs the actors.** In an area only a guest has loaded, that guest's game runs the enemies' AI and movement, so the guest sees no lag. Every result goes back to the host, which checks it and records it: a hit, a kill, a door opened, loot taken. When the host or another player arrives, the actors hand over to the host without a blink. This is the NPC ownership handoff the doc already planned, with the host as referee.

**Phase 1: stay together.** Until the handoff is built (Phase 2), the party plays in the host's area. A guest who walks more than about one cell away gets a warning at the edge, and a guest can't go through a load door into an interior unless the host is there or comes along. Phase 2 removes that limit.

**Splitting up is allowed (picked by Nick on Dec 15).** One player can be out in the wasteland while another is inside a house. There is only ever one copy of each interior for the whole party: a player who walks into a building someone else is already in joins that same place, with the same enemies, bodies, loot and open doors, never a fresh copy of their own. Whoever was there first runs it until the host walks in. This is what the Phase 2 handoff delivers; the stay-together rule above is only the stopgap until it is built.

**Plain answer for Nick:** the host can't load two places at once, nobody's game can. So the host stays in charge by being the referee: it keeps the record of the whole world and rolls every random result, while the game of whoever is standing in an area runs the enemies there and reports back. In the first playable version, everyone stays near the host, and splitting up comes in Phase 2.

**What is built (Dec 24, untested in game).**

- *Who runs it.* Players who stand together (the same area, within about 128 m of each other) share one world. If the host is among them, the host's game runs the NPCs. If not, the game of the lowest player number in the group does, as the area's steward: it announces the actors its game has loaded, the host hands out their network ids and passes its snapshots, animation events and gear on, and the other guests there follow them exactly as they follow the host's elsewhere. Their hits go to the steward's game, and what its enemies do to them comes back as damage. A guest who is alone simply runs its own game. When the host walks in, the steward gives its actors up and the host's game announces its own.
- *What is remembered.* Every game reports the deaths it sees happen to actors of the world itself while no other game is running them. The host keeps the list and tells everyone; each game kills its own copy when it gets there. So a building one player cleared is cleared for all. A death comes off the list once the place has had time to refill.
- *Not yet.* The host taking over in the middle of a fight uses its own positions and health for the living. Threat rules, legendary mutation and body-fall follow run only in the host's game. Actors a steward's game creates while playing are shown, but their deaths are not kept on the list.

### Enemy levels, loot and refills follow the host

Fallout 4 picks most enemies and loot "by level" the first time a player walks into an area, and locks that level for the area until it refills. Each game does this for its own player, so a level 30 host and a level 8 guest get different raiders in the same building, carrying different things, and the building refills for each on its own clock.

- **Levels.** The host tells every guest the level each of its areas is locked at, and the guest's game uses the same. An area the host has not been to yet gets the level it would have for the host's character, so it does not matter who gets there first.
- **Enemies already there.** An enemy picked before the session may still differ. Where the host's enemy is another kind (another name, level or creature), the guest's own is switched off for the session and a copy of the host's kind is shown, the same way legendary enemies are handled.
- **What they carry.** What an enemy wears and holds was already the host's. Now the caps, ammo, chems and junk in its pockets are too, while it lives, so the body holds the right loot the moment it falls.
- **Refills.** A guest's areas refill by the host's clocks, and the "Cleared" marks on the map are the host's.
- **Daily routines.** NPCs near the players follow the host's game at full rate. Calm NPCs further off, or over the full-rate limit, now follow it too, a few times a second, so a settler sleeps, eats and walks the same in every game.

What a guest's game held before (its own levels, clocks and marks) is put back when the session ends.

## Co-op gameplay rules

The party shares one world and one story, but each player keeps their own character: quest progress lives in the host's save, rewards and XP land on everyone, and decisions are made by whoever is talking, with a party vote for the few that lock the story.

### Other players look and act like themselves

On your screen, each friend is drawn by a stand-in character that your game spawns and the mod drives. It should be indistinguishable from the real player.

- **Their own face and body.** The face, hair, beard, eyes, skin tone, makeup and body shape from character creation (and later barber or surgeon visits) are sent when they join and whenever they change. Each stand-in gets its own copy of the character data, so two friends never share a look.
- **Their gear, live.** Equipped armor, clothing, power armor and weapons, including weapon and armor mods and paint, are sent when they join and again on every equip, unequip or mod change. Holstered or drawn weapons match too.
- **Never a generic NPC.** A stand-in has no AI packages, no voice, no idle chatter or greetings, no reactions to the world, and can't be talked to, traded with, recruited, commanded or pickpocketed. It only moves and acts as its player does.
- **Moves like a player.** The stand-in walks, runs, sprints, sneaks and jumps with the real animations, faces the way its player faces, and stays on the ground. Its position comes from its player, but the game's own movement plays the animation.
- **Only where the game is loaded.** A friend in another building has no stand-in on your screen, and neither has a friend who is outdoors but farther away than your game keeps loaded (two cells each way with the default `uGridsToLoad`, roughly 120 to 170 m). The stand-in is taken away when they leave that reach and placed again when they come back, half a second after they are inside it. A stand-in that still ends up in no cell, or in a cell your game has not loaded, is placed again after one to two seconds. (Dec 22: a player who gave up in Concord, respawned in Sanctuary and ran back stayed invisible, because the stand-in had been placed and moved into an unloaded cell while they were still far away; the log lines are "outside what our game has loaded", "back in reach" and "which our game has not loaded".)
- **How it works.** Appearance and equipment are small reliable messages that name game forms by FormID, which is safe because the join handshake already requires matching load orders. Weapon and armor mods travel as lists of mod FormIDs. Items from mods the host lacks can't occur, for the same reason.
- **Phase.** Phase 1, with the stand-ins themselves: gear sync first, then face and body.

### Shared progress

- **One campaign, owned by the host.** The world, quest stages, factions and settlements live in the host's save. Guests' characters (level, SPECIAL, perks, inventory, caps, appearance) live in their own co-op character file.
- **Everyone present gets credit.** When a quest stage completes, every player within the same cell or about 8,000 units gets the XP, and quest reward items and caps are given to each of them, not split.
- **Story-locking choices get a vote (built Dec 23, `party_vote`).** A choice that shuts a faction out for good is held until the party has voted. Everyone gets a panel with the question, the count and the time left, and answers with F7 (yes) or F8 (no) or in the Co-op window. The most votes win, the host decides a tie, and a player who has not answered when the time runs out is not counted (tie-break and time limit picked by Nick on Dec 15; 60 seconds, `vote_seconds`). Whoever made the choice has voted yes by making it; a tie the host has not voted in is a no. Everyday dialogue choices are made by whoever is talking.
  - **Which choices.** The list is quest stages in the INI (`vote_choices`), read out of the game's own quest scripts: stepping into the Institute's relay to Mass Fusion after the game's own warning (InstMassFusion 30, makes the Brotherhood an enemy), the Brotherhood's flight to Mass Fusion becoming available (BoS303 20; lifting off makes the Institute an enemy), Kells' order to wipe out the Railroad (BoS302B 30), turning on the Railroad on Father's order or by telling Desdemona (RRKickOut 100), handing over the weapons for the synth uprising (RR201 780; the fight that follows makes the Institute an enemy) and ordering the Minutemen's artillery to fire on the Prydwen (MinDestBoS 300). Choices that lead to the same break share a group and are decided together.
  - **How.** The game sets a quest stage through one function, called from three places (scripts and the console, and a dialogue line's or scene's own stage). The plugin takes over those three calls (game 1.11.240, bytes checked first). In a session with two or more players a listed stage is not set; the game is told "not done" and the host opens the vote. On a yes the game that held the stage sets it, its script runs as it would have, and quest sync carries it to everyone. On a no it stays unset: the game may ask again after `vote_retry_seconds`, and the Co-op window lists what is held with a button to call the vote again (or, outside a session, to carry it out).
  - **Limits.** Turning a faction hostile by shooting its people is the game's own rule and is not voted on. The Far Harbor and Nuka-World endings are not on the list yet. A save made while a choice is held does not remember the hold. Untested in game: whether each held stage's script copes with the up to 60 seconds between the choice and the stage.
- **Campaign handoff (later).** If the host is away, they can export the campaign (their save plus a manifest) so another party member can host it, and the guests' character files keep working with it.

### Skipping the intro

- **Guests never play the intro.** Joining a session opens a short character setup instead: the game's own face editor and SPECIAL screen, run in a holding cell, then the guest is placed next to the host.
- **Intro skip (built Dec 14, Nick's request).** On a new game the player creates their character at the bathroom mirror as usual. As soon as they confirm it, the S.P.E.C.I.A.L. menu opens, the screen fades out, and they load straight into post-war Sanctuary, wearing the Vault 111 suit with the Pip-Boy on. The pre-war morning, the bombs, Vault 111 and the cryo scenes are skipped. The plugin does it: when the Looks menu closes on a new game, it ends the intro quests (War Never Changes, MQ101, and its helper quests), sets the year to 2287, gives and equips the suit and Pip-Boy, sets Out of Time (MQ102) to stage 10 (left the vault) and stage 15 (radios on, Dec 20: without it the Pip-Boy listed no stations) and moves the player to Sanctuary. Games skipped by an older build get stages 10 and 15 a few seconds after loading, when they are outdoors (`intro_skip_radio`). The intro hides most of the HUD for character creation and gives it back at a point the skip jumps over, so the skip sets the character-creation HUD mode back to normal at its end and on every load of a game whose intro is over (`intro_skip_hud`, Dec 20: no health or AP bars after a skipped intro). The mirror changes the character's record (sex, head parts, face), and the other players build their stand-in from that record, but the body on the player's own screen is only built again when something asks; so at the end of the skip the plugin has the game rebuild the player's own body and head from the record, and a few seconds after every load it checks that the head is built from the character's own face part and rebuilds it if not (`own_head_fix`, Dec 21: a new female character looked right to the other player and wrong on its own player's screen while both logs showed the right, female head parts in the record; the log line is "own head"). The test after that showed the rebuilt head and the old one together ("both faces at once"), so the same check also hides any shape on the player's own body that is named after a head part the character's record doesn't have. These steps are a list of console commands in the INI (`intro_skip_commands`), so they can be tuned without a new build, and the log records both quests' stages and objectives before and after. Since Dec 22 (Nick's request) the part before the face editor is cut as well: the "War never changes" film is closed as soon as it starts (`intro_skip_movie`), and the talk at the mirror is skipped by stopping the mirror scene at its first line and opening the face editor with the same call the scene makes at its end (`intro_skip_mirror_talk`; if the editor has not opened four seconds later the scene is started again, so the worst case is the game's own talk). A new character also arrives with a 10mm pistol and 60 rounds (`intro_skip_starter_kit`). On by default (`skip_intro = 1`); 0 gives the normal intro. Open questions for the first test: which Out of Time stage Codsworth expects (the log will show it), and whether the player's name is asked for anywhere else. Phase 1.
- **Joining opens after the vault.** Guests cannot join while the host is in the pre-war or Vault 111 sequence, because those scenes are scripted for one player.

### Dialogue: one talker at a time

- Starting a conversation asks the host for a **dialogue lock** on that NPC, using the same request-then-confirm rule as doors. The first request wins.
- Anyone else who tries to talk to that NPC sees "Nick is talking to them" and can stand nearby to see the subtitles. Their own dialogue options stay closed.
- For scripted scenes with several NPCs, the lock covers every NPC in the scene.
- The lock is released when the conversation ends, the talker walks more than about 1,000 units away, disconnects, or is idle for 60 seconds.

### Vendors: everyone can trade at once

- Barter is exempt from the dialogue lock. Each player opens their own barter screen with the same vendor at the same time.
- The vendor's stock and caps belong to the host. Every buy or sell is a transaction request (item, count, price) that the host checks against current stock and vendor caps, then broadcasts. Open barter screens refresh within a few hundred milliseconds.
- Prices are still worked out per player (Charisma, perks), and the host checks they are within the expected range.
- If two players buy the last item, the first confirmed purchase wins and the other screen refreshes to show it sold out.

### Survival difficulty

- **The host's difficulty owns the session.** Whatever difficulty the host's save is on applies to every player for the whole session. Guests cannot pick their own, and the difficulty option is locked for everyone while a session runs, the host included. To change it, the host ends the session, changes it in single player, and hosts again.
- **On Survival, guests get every Survival rule.** No fast travel, hunger, thirst, fatigue and illness, no manual or quick saves, heavier ammo and chems, no enemy markers on the compass, slower healing, and higher damage dealt and taken. A guest can't join a Survival host on Easy and fast travel or skip eating.
- **How it is enforced.** The host sends its difficulty in the join handshake. The guest's plugin sets the game to that difficulty before the guest appears in the world, and puts it back if anything changes it during the session (the settings menu, the console or another mod). Fast travel and save checks read the host's setting, not the guest's. When the guest leaves, their game returns to the difficulty it had before.
- **Characters are tagged.** A co-op character created on Survival is tagged as Survival. Taking it into a non-Survival session (or the reverse) shows a warning and needs confirmation.
- Hunger, thirst, fatigue, illness and adrenaline are tracked by each player's own game and shown to the party on the HUD.
- **Saving follows Survival rules.** The campaign saves only when the party sleeps. Sleeping needs every player lying in a bed (see Sleeping); the host's world save and every guest's character file are written at that same moment, so they always match. A guest who disconnects keeps their character as it was at the last party sleep, which prevents duplicating items by quitting.

### Downed and revive

- When a player's health reaches zero they go down instead of dying: they fall into the same bleedout state followers use, can crawl and fire a pistol, and a bleedout timer starts. This includes the host (decided Dec 14): during a session the game's own death and reload never run for anyone, so the host going down never ends the session. Phase 1.
- Timer: 90 seconds on normal difficulties, 45 seconds on Survival. Damage taken while down shortens it.
- Any teammate can activate the downed player to revive them, which uses one **stimpak from the rescuer's inventory** and brings them back at 25% health. No stimpak, no revive.
- When the timer runs out, the player has **bled out** and watches the party (spectator camera on a teammate) until they respawn.

### Healing a teammate (must-have)

A player can use a stimpak or another aid item on a teammate, not only on themselves. Nick marked this as mandatory on Dec 15, so the stimpak part is in Phase 1.

- **How.** Stand within reach of a teammate, look at them and press the Use on teammate key. It gives a stimpak by default; holding the key opens a short list of the aid items you carry.
- **What can be given.** Phase 1: stimpaks and RadAway. Phase 2: Rad-X, Med-X and the other chems, food and water.
- **Whose item, whose effect.** The item leaves the giver's inventory and its effect lands on the receiver exactly as if they had used it: healing over time, addiction risk and, on Survival, the thirst a stimpak causes. Proposed: the giver's Medic perk sets how much a stimpak heals.
- **Rules.** It works in combat. The receiver sees who healed them, and the party frames show it. A downed teammate is brought back with the revive above; this is for teammates still standing.
- **How it is built.** The giver's game sends "use this item on that player", the host checks reach and that the giver has the item, and the receiver's own game applies it. It is the same path as the stimpak revive.

### Respawn

- **Party wipe (everyone down or bled out, host included):** everyone respawns together at the nearest settlement the party owns, and each player drops some caps where they fell. Decided by Nick on Dec 15; it replaces the Dec 14 rule of respawning at the last bed. The world keeps going and nothing is reloaded, so no one loses progress or has to load a save again (like the respawn system in the LoreRim modlist for Skyrim). The dropped caps lie in a bag at that spot, and anyone in the party can pick them back up. Proposed and open to change: 10% of the caps each player carries, and Sanctuary when the party owns no settlement yet. On Survival, everyone also wakes up with high fatigue, and their junk and aid items stay in the same bag. Phase 1.
- **One player bleeds out while others fight on:** they respawn next to a living teammate once the party has been out of combat for 30 seconds. On Survival they come back with high fatigue, and their junk and aid items stay in a bag at the spot where they fell, which anyone can loot to carry back. On other difficulties there is no penalty.

### The game never pauses in a session

While a session is running, the world keeps going for every player, as in an online game: if one player pauses, alt-tabs or opens a menu, nobody else's game freezes and their own character stays in the world.

- **Menus don't pause.** The pause menu, Pip-Boy, inventory, containers, barter, dialogue, workbenches, terminals and the map stay open over a live world. The plugin clears the game's "pauses game" flag on those menus while a session is active and restores it when the session ends.
- **Alt-tab doesn't pause.** The plugin turns on the game's own `bAlwaysActive` setting for the session, so the game keeps running and sending updates when its window loses focus.
- **Pip-Boy slow-down is off** in a session, like VATS.
- **Protection while in a menu:** a player standing in a menu is still a valid target. To avoid unfair deaths, a player who has had a full-screen menu open for more than 3 seconds takes 50% less damage, and the party frame shows "In menu". The loading screen on fast travel or entering a building keeps that player invulnerable until they are back in control.
- **Saving** follows the session's save rules (party sleep on Survival, host autosave otherwise), never a pause-menu save that would freeze others.
- Phase: all of this is Phase 1 (decided Dec 14): the Escape menu, Pip-Boy, every other menu, alt-tab, loading screens and VATS keep the game running for everyone. The game has no INI setting for this, so it is built into the plugin: it hooks the menus that pause and the game's pause counter, and turns off the slow motion of the Pip-Boy, VATS, Jet, Overdrive and kill cams. In Phase 1, VATS works without slowing the world (or is off in a session until that is ready); the full Fallout 76 style targeting stays in Phase 4.

### Frame rate: every PC runs High FPS Physics Fix

Every player needs [High FPS Physics Fix](https://www.nexusmods.com/fallout4/mods/44798) installed to host or join a session (decided Dec 15). Fallout 4 steps its physics by a fixed sixtieth of a second per frame, so above 60 frames a second physics and game speed run fast, and two PCs at different frame rates would disagree about everything that moves.

- Enforced by the plugin: each game checks itself. Without the fix it neither hosts nor joins, and the Co-op window says why. The INI key `require_high_fps_fix` turns the check off for testing only.
- Not bundled: its author forbids re-uploading it, the same as F4SE and Address Library. The launcher fetches it from Nexus with the player's own account.
- Co-op timing is in real seconds, never in frames (ticks, velocities, stand-in placement), so a 70 FPS host and a 30 FPS guest see the same motion as long as each game's own clock runs right.
- Measured on every PC: the log and the F6 Debug tab show "frame pace" with frames a second, the game clock against real time (1.00 is right) and the physics step.
- Open: a test above 60 FPS on the two test PCs has to confirm the game clock stays at 1.00 with the fix. Later: each player's frame rate and game clock shown to the party.
- Phase: Phase 1.

### Party frames

A stack of up to three frames on the left edge of the HUD, one per other player, shows at a glance who is hurt, who is down and where everyone is.

*Diagram: Party frames sit mid-left, clear of quest updates and your health bar (party frames mock-up · healthy, downed and far-away states)*

- **Placement:** mid-left, below where quest updates appear and above your own health bar. Frames follow your HUD color setting, so they match the Pip-Boy green or whatever color you chose.
- **Each frame shows:** name, level, a star on the host, and a health bar with radiation shown the way vanilla shows it. A second line shows power armor condition when worn, and on Survival a hunger, thirst or fatigue icon only when it reaches a warning level.
- **Downed:** the frame turns red and the countdown replaces the status line. A compass marker points to the downed player. When a player bleeds out, the frame greys out and reads "Respawning after combat".
- **Activity and distance:** "Talking", "Trading", "In Pip-Boy" or "Reconnecting" when relevant. When a player is more than 100 m away, the frame shows distance and direction.
- **Settings:** on or off, compact mode (name and bar only), and left or right side.
- **How it works:** health already travels in every player snapshot. Status changes (downed, activity, power armor, Survival warnings) are sent as small reliable events when they change. The frames are a Scaleform HUD widget added through F4SE.
- **Phasing:** names and health bars arrive in Phase 1 with the MVP. Downed countdowns, activity, distance and Survival icons arrive in Phase 2 with revives.

### Shared map markers

- Each player can drop a custom marker on the Pip-Boy map, and ping a spot in the world with a hotkey. Both show on every player's map and compass in that player's color, and a ping fades after 30 seconds.
- Quest markers for the host's active quest show for everyone; each player can still track side quests of their own.
- Teammates themselves appear on the compass and map at all times.

### Player-to-player trading

- Activating a teammate opens a trade window: each side offers items and caps, and the trade happens only when both press Accept on the same offer. Changing the offer clears both Accepts.
- The host runs the trade as one transaction with an ID: both players' items are held, then swapped together. If either player disconnects or the game crashes mid-trade, nothing moves, so items can't be duplicated or lost.

### Shared settlements

- Any player can enter Workshop mode at a settlement the party owns, and several can build there at the same time against one shared build limit. Each placement, move or scrap is a request the host confirms, then broadcasts with the object's form, position and rotation.
- The workshop's stored junk, resources (food, water, defense, power), settlers and supply lines live in the host's save and stay in sync for everyone. Everyone can see and use the same workbench inventory.
- As built (untested in game): the host's game reads the workbench's values of every settlement a player stands in and each guest sets its own workbench the same; who a bed, crop or guard post belongs to is the host's, and a guest's assigning is a request the host's game carries out with the game's own settlement script; wires are told with their two ends and strung again in every game, so each game's own power grid gives the same result; switches and powered doors share their on/off state; a guest's turret is placed in the host's game, which is the one that fights.
- Settlement attacks and the Minutemen's radiant quests are rolled by the host's game only, the same way as random encounters: a guest's game passes them over unless the host's game runs them.

### Co-op VATS (Fallout 76 style)

- In co-op, VATS never slows time, for anyone. Holding VATS locks onto the nearest target in view and shows hit chance per body part; firing works as normal and costs AP the same way VATS does in single player.
- Perception, VATS perks and critical hits keep working: the critical meter still fills, and you spend it while locked on.
- This replaces the game's slow-motion VATS only while in a session; single player is unchanged.

### Assist XP and kill credit

- Anyone who dealt at least 10% of an enemy's health in the last 30 seconds before it died gets full kill XP, not just the player who landed the final shot.
- "Kill X" objectives in quests and challenges count for everyone who earned assist credit.

### Survival alerts on party frames

- On Survival, a teammate's frame flashes once when their hunger, thirst or fatigue reaches a warning level, or when they catch an illness, and the matching icon stays on their frame until it's dealt with. That way someone carrying spare water or antibiotics knows who needs them.

### Companions: host only, off by default

- Co-op sessions start with no companions. Guests can never recruit one; their "come with me" dialogue options are hidden.
- The host can turn on one companion (Dogmeat included) for quests that require one, and quest scripts that force a companion onto the player give it to the host.
- A host's companion is a host-owned NPC like any other: it syncs to everyone, and it does not count toward enemy scaling.
- As built (untested in game): the host's commands to a companion are seen by everyone because the companion is a host-owned NPC; its affinity values are copied to the same character in each guest's game, with "liked that" shown there. A guest's own deeds do not move affinity yet.

### Enemy scaling with party size

Enemies get tougher for each extra player, the way Diablo does it: mostly more health, a little more damage, and better rewards, so a full party fights longer battles without getting one-shot.

| Players in area | Enemy health | Enemy damage | Legendary chance |
| --- | --- | --- | --- |
| 1 | 100% | 100% | Normal |
| 2 | 160% | 110% | +25% |
| 3 | 220% | 120% | +50% |
| 4 | 280% | 130% | +75% |

- **Counted locally, not globally.** The multiplier uses the number of players within about 8,000 units of the fight, so a player exploring alone elsewhere does not face 4-player enemies.
- **Applied in the damage step, not by editing enemies.** Instead of changing each NPC's health, the target's owner divides incoming player damage by the health multiplier, and enemy hits on players are multiplied by the damage multiplier. Health bars show a percentage, so they read as tougher enemies, and nothing has to be patched in the game's data. Scaling updates the moment someone joins or leaves, and works with any enemy, including modded ones.
- **Bosses and legendaries** use the same table. Every player gets their own legendary roll on a kill, on top of the shared loot in the body (confirmed by Nick on Dec 15). The host rolls one legendary item for each player. Each player sees only their own in the body and only they can take it, so nobody races for the drop. If hiding items per player in one body proves unworkable, the item goes straight into that player's inventory with a notice.
- **Host setting:** Off, Normal (the table above) or Hard (+80% health per extra player and +15% damage). Survival uses the same values, since Survival already raises damage for everyone.
- Values are a starting point to tune in playtests.
- **As built (untested in game).** Health and damage follow the table, Normal by default, set by the host's `enemy_scaling` (0 off, 1 normal, 2 hard) and sent to every guest. Each game scales its own player's hits where it works them out: part of the health an enemy lost is given back before the game reacts, so a hit that would have killed leaves it standing. Enemy hits on players are raised in the host's game, which works them out for everyone. The legendary chance uses the game's own difficulty multipliers (`fDiffMultLegendaryChance_*`) in the host's game, counted around the host, and is put back when the session ends. Players count within 115 m (8,000 units). A legendary roll for each player is not built yet.

### Who enemies attack: threat rules

The host's game decides every enemy's target, from a threat score the enemy keeps for each player, companion and turret (decided Dec 15). Guests never pick targets for the host's enemies; they see the result.

| Rule | What it does |
| --- | --- |
| Threat score | Damage dealt adds the most threat, then being close, then being in the enemy's line of sight. The enemy attacks the highest score. |
| Lost sight | A target hidden for about 3 seconds loses threat fast and the enemy switches to the next visible player. It may still search the last spot it saw them. |
| Stickiness | An enemy switches only when another target's threat is clearly higher, about 30% more, so it does not flip back and forth. |
| Taunt moments | Whoever just hit it hard or scored a critical hit pulls it right away, so a teammate can save someone. |
| Stealth | Sneaking players build threat slowly. An undetected sneak attack starts no aggro until the enemy spots the attacker. |
| Downed players | A downed player is ignored unless nobody else is in reach, which gives teammates a fair revive window. |
| Spread out | In a group, no more than about 60% of the enemies focus one player, unless that player is the only one visible. |
| Distance | A player more than about 50 m away is dropped as a target, so the enemy fights whoever is near. |
| Companions and turrets | They add threat the way players do, so they can draw fire. |

Where two rules meet, they resolve in this order:

1. A taunt overrides the 30% stickiness margin.
2. An undetected sneak attack is not a taunt, even though it is a critical hit. Stealth wins until the enemy spots the attacker.
3. Distance and lost sight both work through threat decay, not as separate switches.
4. The 60% spread cap applies after threat ranking: an enemy over the cap takes its next-highest valid target.
5. A downed player is targeted only when no other player or companion is valid.

- Phase: Phase 1, built on host-owned NPC sync and combat sync. The numbers (3 seconds, 30%, 60%, 50 m) are starting values, set in the INI.
- Open: how the plugin steers the game's own target picking. The engine chooses targets itself; the route to overrule it (feeding its threat values, or setting the combat target directly) has to be found and tested in game.

### Time of day and weather: one clock, one sky

Everyone in a session sees the same hour and the same sky. Nick's requirement is that this is exact, not roughly close, so the host owns both and guests never roll their own.

- **The host's clock is the only clock.** The host sends the game hour, days passed and timescale when a session starts (in the Welcome message, so late joiners start in sync), whenever they change, and every 5 seconds. Guests apply it and stop their own clock from drifting: under one game minute apart, the guest's timescale is nudged until they meet; more than that, the guest's clock jumps to the host's.
- **The host's weather is the only weather.** Only the host's game picks weather. Guests turn off their own weather rolls and receive the current weather, the weather it is changing to, and how far the change has got, so the sky blends at the same pace on every screen. Radstorms, fog and rain start and stop together. Radiation damage from a storm still lands on each player where they stand.
- **Interiors.** A player indoors keeps the shared clock. On stepping outside they get the host's current sky at once, with no random roll.
- **Skipping time is a party decision.** Sleeping, waiting and fast travel move everyone's clock, so the party decides them together (for sleeping and waiting, lying down or sitting is the yes: see the next section). When a skip passes, the host advances the clock and every guest jumps with the same fade.
- **Survival.** Hunger, thirst and fatigue tick on the shared clock, so nobody gets hungry faster than the host.
- **Gate.** Two PCs side by side for 30 minutes, through an interior, a radstorm and a party sleep, show the same hour within one game minute and the same weather.

### Sleeping: lying down in a bed is the yes

Sleeping works as in Minecraft: one player lies down and picks the hours, and the time passes once every player is lying in a bed. There is no popup to accept; getting into a bed is the answer. Decided by Nick on Dec 15. Phase 2, not built.

1. **Someone starts it.** A player uses any bed, mattress or sleeping bag and picks the hours in the normal sleep menu. The menu gains one quick choice, "Until morning" (6:00 AM on the host's clock). Their character lies down and no time passes yet.
2. **Everyone else is told.** Each other player sees a message such as "Dana wants to sleep 8 hours. Find a bed." The party frames show the count, for example "1 of 3 in bed".
3. **Lying down is the yes.** The others can be anywhere in the world, and each uses whatever bed is near them. They are not asked for hours: they join the first sleeper's choice.
4. **The night passes for everyone at once.** When the last player lies down, every screen fades out, the host moves the clock forward by the chosen hours, and everyone wakes at the same time of day.

The rules around it:

- **Cancelling.** If the first sleeper gets up, the sleep is off for everyone. Anyone else who gets up no longer counts as in bed. If not everyone is in a bed within 2 minutes, the sleep is cancelled and the party is told who was still up.
- **The game's own bed rules stay.** A player can't lie down with enemies nearby or in a bed that isn't theirs to use, and an attack on any sleeper wakes the whole party without skipping the hours. A sleep can't start while a player is downed.
- **Rest comes from your own bed.** Healing, the Well Rested bonus and, on Survival, how much tiredness is taken away follow the bed each player is lying in, so a sleeping bag rests you less than a real bed.
- **Saving.** On Survival the moment the party falls asleep is the party's save (see Survival difficulty).
- **Waiting** follows the same pattern with seats: one player sits and picks the hours, and time passes once everyone is seated. Proposed, not yet confirmed by Nick.

**How it can be built.** Because every player is in a bed, each PC can run the game's own sleep for the same hours at the same moment, so healing and Survival needs are handled by the game itself. The host's clock stays the reference and guests are corrected to it on waking. The unknown is holding the sleep menu's confirm until the last player is in bed, without the local game skipping time on its own. That needs a test build before anything else.

**Open questions for Nick:**

- Is 2 minutes the right time to find a bed?
- May the host force the sleep through when one player is away from the keyboard?

### Fast travel: the party goes together

Fast travel moves the whole party at once, after a ready check. Picked by Nick on Dec 15. It exists only outside Survival, because Survival has no fast travel. Phase 2, not built.

1. Any player picks a destination on the map as usual.
2. Everyone else sees a message such as "Dana wants to fast travel to Diamond City" and presses one key to accept or another to decline.
3. When everyone has accepted, every screen fades, the host moves the clock forward by the travel time, and the party arrives together.

- A decline, or no answer within 30 seconds, cancels it. The 30 seconds is a proposal.
- The game's own limits stay and are checked for every player, since everyone travels: not in combat, not with enemies nearby, not from most interiors, not while over-encumbered.
- Players who had split up are brought back together by it.
- To reach one teammate without moving the party, the Teleport to party button is the tool.

### Scripted scenes that move one player

When a scripted scene carries one player somewhere else, every other player gets an offer to teleport to them once the scene is over, so nobody is left stranded. Picked by Nick on Dec 15. Phase 3 with the quest work, not built.

- **Which scenes.** Story moments that move a player by script and not on foot: the Institute teleport, Vertibird rides, the arrival on the Prydwen and similar. They are listed by quest stage in a data file, so the list can grow without a new build.
- **During the scene** the others keep playing where they are. The world does not pause, and the player in the scene can't be hurt until they have control again.
- **When it ends**, each other player sees a message such as "Dana is now at the Institute. Press the key to join." The offer stays on the party frame until it is used or the players are together again.
- **Taking the offer** loads the area and places the player beside their teammate. It works on Survival and has no cooldown, because the game moved the first player and no one chose to travel. It is refused only while the joining player is in combat.
- **Where the game can carry everyone**, such as a Vertibird with free seats, the party rides together and the offer is the fallback for anyone who missed it.

### Containers and benches: one player at a time

Only one player can have a container or a crafting bench open at a time, so two players can't take the same items and duplicate them. Picked by Nick on Dec 15.

- **Containers and corpses.** The first player to open one holds it. Anyone else who tries sees "In use by Dana" and can open it as soon as it is closed. The party stash follows the same rule.
- **Crafting benches** (weapons, armor, chemistry, cooking, power armor station) work the same way, one player per bench. Two players at two different benches drawing on the same workshop junk is fine: the host confirms each craft, so the same junk is never spent twice.
- **Vendors are the exception.** Several players can trade with one vendor at once (see Vendors).
- **The hold ends** when the player closes the menu, walks away, is downed or disconnects, so nothing stays locked.
- **Second safety net.** The host still confirms every single take, as for all world objects, so even a failed lock can't create a copy.
- **When.** Containers and corpses in Phase 1 with the container sync; benches in Phase 2.

### More co-op features for later phases

These were added on Dec 13 from a list of ideas. Each has a phase in the table below; none is built yet.

- **Ping system.** One key marks an enemy, item or spot for the whole party, with a short sound and a marker that fades. It extends the shared map markers.
- **Voice chat.** Proximity voice through Steam (louder when close, silent when far), plus a party-wide channel on a push-to-talk key.
- **Shared quest log.** Objectives update for everyone, and the log shows who is carrying each quest item. It also shows which quest each partner is tracking, and their objective markers appear on your compass and map in that player's color (picked by Nick on Dec 15).
- **Synced world state.** Doors, terminals, locks, containers, and objects that are killed, picked up or removed look the same for everyone. Phase 1 covers containers, pickups and doors; terminals, locks and removed objects follow.
- **Party sleep or wait vote.** One player lies down and picks the hours, and the time passes once every player is in a bed (see Sleeping, above). Nobody skips hours alone.
- **Co-op crafting.** At a party settlement, workbenches can draw junk and components from every player's stash there.
- **Power armor sync.** Getting in and out, frame and piece damage, paint and mods, and fusion core drain, all visible to everyone (confirmed by Nick on Dec 15). A player's stand-in wears their suit and plays the enter and exit animation. A frame with someone in it can't be entered or stripped by another player. An empty frame is a world object the host keeps: where it stands, its pieces and its core. Proposed: getting in and out and the suit showing on the stand-in move up to Phase 2, because suits appear as early as Concord; damage, cores, paint and mods stay in Phase 4.
- **Vertibird and vehicle rides.** Everyone boards the same Vertibird and rides it together, with the host's flight path, and one player mans the minigun (confirmed by Nick on Dec 15). Unknown until tested: the game's Vertibird has one gunner spot and one companion seat, so seats for a third and fourth player have to be found on the model or added. A player who missed the flight gets the offer to teleport to the riders when it lands (see Scripted scenes that move one player).
- **Busy indicator.** While a player pickpockets, hacks or picks a lock, the others see a busy icon over them and on their party frame, and the action can't be interrupted by another player.
- **Friendly fire toggle.** Chosen by the host: off, or on with full damage, including explosives and Fat Man splash.
- **Join-in-progress catch-up.** A late joiner gets the host's world state, quest stages, clock and weather, and appears next to the party.
- **Drop-in, drop-out saves.** A guest's character, gear and progress save on their own PC when they leave, and come back the next time they join this host.
- **Party stash.** A shared supply crate in every settlement the party owns, for ammo, aid and anything else, that anyone in the party can use (picked by Nick on Dec 15). Its contents live in the host's save and one player opens it at a time. Proposed: every crate opens the same stash, except on Survival, where each settlement's crate is separate because hauling goods matters there.
- **Teleport to party.** A button that moves you to a teammate, with a cooldown. It is blocked in combat and in Survival. The offer after a scripted scene is separate and works on Survival too.
- **Shared reputation.** Standing with factions and companions is shared, so one player's choice can't quietly lock another out of a quest line.

Thirty more were added on Dec 14. They are grouped below, and each has a phase in the table.

**Combat and gameplay**

- **Synced enemy aggro.** Enemies choose targets among all players, not just the host. The host's game runs the AI, so this means making each stand-in a real combat target that enemies can detect, chase and shoot. Clearing Concord needs it, so it is Phase 1.
- **Shared kill credit for quests and bounties.** A quest kill or a bounty target counts for the party, whoever landed the shot.
- **Synced grenades, mines and traps.** Thrown grenades, placed mines, tripwires and turrets behave the same for everyone, and a mine one player placed can hurt enemies that chase another.
- **Synced weapon effects.** Legendary effects, explosions, crippled limbs, dismemberment and ragdolls look the same on every screen. Ragdolls are simulated by the host and sent as a few key poses, so they can differ slightly in detail but end in the same spot.
- **Companion commands.** Whoever owns a companion can command it. Companions stay host-only for required quests, as above.
- **Radiation, chems and addictions per player.** Each player keeps their own, and the party frames show rads, active chems and addictions.
- **Co-op perk tab.** Party-wide perks, such as a co-op version of Lone Wanderer that rewards fighting close together instead of alone.
- **Workshop attack alerts.** Every party member gets the settlement attack and defense alerts wherever they are, with the settlement's name and a map marker, and anyone can respond (confirmed by Nick on Dec 15).

**Social and communication**

- **Chat channels.** Party, proximity and system messages, each with its own colour in the co-op window.
- **Ping wheel.** Holding the ping key opens a wheel with Enemy, Loot here, Go here and Wait. It extends the ping system.
- **Party leader.** The host leads. If host migration works, leadership moves with the session when the host leaves.
- **Kick, ban and invite-only.** The host can kick or ban a player, and switch the lobby between invite-only and friends can join.
- **Nameplates.** Player names over heads, fading with distance, with the distance set in the settings.
- **Holotape sharing.** One player can play a holotape for everyone nearby, and partners standing at a terminal see the same screen as the player using it (picked by Nick on Dec 15). What a terminal does, such as opening a door or switching off a turret, is already synced as world state. Holotape games stay private to the player.
- **Synced radio.** Every station plays the same song at the same moment for everyone, Diamond City Radio included (Nick on Dec 15: for sure). The host owns each station's position: which track or DJ line is playing and how far in. Each player still picks their own station and volume, and radios standing in the world follow the same clock. Unknown until tested: the game runs stations as scripted scenes, so making a guest's radio start a given track at a given second needs a test build. Proposed: Phase 2, raised from 3.

**World and progression**

- **Shared map discovery.** A location one player discovers is discovered for all, including fast travel.
- **Bobbleheads and magazines.** Shared by the whole party (Nick, Dec 20; replaces the Dec 15 own-copy rule). Whoever picks one up, every player gets the item and its bonus in their own game, and the world’s copy disappears for everyone. The host keeps the party’s list, starting with what the host’s save already has, and every player who joins later gets all of it. Each one counts once.
- **Two players in build mode.** More than one player can build in the same settlement at once (confirmed by Nick on Dec 15). The settlement has one shared build limit, kept by the host, that counts everyone's objects. An object a player is holding or moving is theirs until they place it. If two players scrap the same object, the first request wins.
- **Synced vendor stock and caps.** An item one player buys is gone for the others, and the vendor's caps are the same for everyone. This works with simultaneous trading.
- **Fair XP across levels.** A per-player XP and level curve, so a low-level guest catches up and a high-level one is not held back.
- **Party achievements and a session summary.** Party-wide achievements, and a summary of kills, loot and quests when a session ends.

**Technical and quality of life**

- **Host migration (built, untested in game).** When the host leaves, or its game or connection is gone for 15 seconds, the session goes on with the guest who has been in it longest as host. No save is loaded and nobody sees a loading screen: every game keeps running, the new host's game becomes the truth from that moment, and the other guests connect to it by themselves. Everyone keeps their player id, so what each player built or dropped stays theirs. The host keeps a copy of its records (what a late joiner is told: containers, quests, collectibles, doors, locks, what was built) with that guest, renewed every 10 seconds, so little is lost even when the host's PC just dies. The old host can join again later and is the same player as before. What does not carry over: actors that only the old host's game had made are run by the new host's game from where they stood, and ids the old host's game made while playing (bodies, spawned enemies) are forgotten in the records. Over direct IP the new host needs its port forwarded like any host. If the heir's own connection is what broke, it ends up hosting alone while the others stay with the old host. INI `host_handover`, `handover_wait_seconds`.
- **Reconnect (built, untested in game).** A guest's place in the session outlives its connection. A guest that loses the host keeps trying to get back in for two minutes (INI `rejoin_seconds`); meanwhile its own game runs on, the others' stand-ins are gone and the host's actors are its own game's again. Back in, it is the same player, and the host tells it only what happened while it was away (container changes, collectibles, quest progress, rewards) and how the world stands now. A guest whose game crashed finds its place again too: the plugin notes it in `WastelandParty.session` next to the INI, good for a day. Its character and gear are whatever its own save holds. A place is only given away when the session is full, and then the one whose player has been gone longest.
- **Desync detector.** The host checks objects that have drifted, corrects them and logs each correction.
- **Connection display.** Ping, packet loss and bandwidth for each player in the F6 window.
- **API for other mods.** Other F4SE mods can register their own data to sync through the co-op session.
- **Controller support.** The co-op window and the ping wheel work with a controller.
- **Settings menu.** Keybinds, nameplates, voice and UI scale in the co-op window, saved to the INI.
- **One-click crash report.** After a crash, the co-op window offers to pack the log and crash report into a zip and open the bug page. Nothing is sent unless the player clicks.
- **First-time setup.** A short guide in the F6 window the first time it opens: name, keys, and how to host or join.

**Kill feed and combat log (picked by Nick on Dec 15).** A small feed in a corner of the screen shows who killed what and who went down or was revived, for example "Dana killed a Raider Psycho" or "Sam is down". Legendary kills stand out. Lines fade after a few seconds, the full log of the session is in the co-op window, and the feed can be switched off in the settings. It needs only data the session already carries. Phase 2.

| Feature | Phase |
| --- | --- |
| Guest character setup, Quick Start | 1 |
| Party frames: names and health | 1 |
| Party sleep and synchronized saves | 2 |
| Enemy scaling with party size | 2 |
| Shared map markers and pings | 2 |
| Player-to-player trading | 2 |
| Assist XP and kill credit | 2 |
| Party frames: downed, activity, distance | 2 |
| Dialogue lock, shared quest credit, major-choice vote | 3 |
| Simultaneous vendor trading | 3 |
| Host's difficulty applied to guests and locked | 1 |
| Full Survival rules and Survival alerts on party frames | 3 |
| Companions: host only, off by default | 3 |
| Co-op VATS without slow motion | 4 |
| Shared settlements and Workshop mode | 4 |
| Campaign handoff to another player | 4 |
| Party sleep (lying in a bed is the yes) and wait, shared time skips | 2 |
| Ping system | 2 |
| Proximity and party voice chat (Steam) | 2 |
| Synced world state: terminals, locks, removed objects | 2 |
| Busy indicator for pickpocket, hacking and lockpicking | 2 |
| Friendly fire toggle (host) | 2 |
| Join-in-progress catch-up | 2 |
| Drop-in, drop-out guest saves | 2 |
| Teleport to party (cooldown; not in combat or Survival) | 2 |
| Shared quest log: partners' tracked quests and markers, quest-item carrier | 3 |
| Shared faction and companion reputation | 3 |
| Co-op crafting with shared workbench junk | 4 |
| Party stash: a supply crate in every owned settlement | 4 |
| Power armor sync: damage, fusion cores, paint and mods | 4 |
| Shared Vertibird and vehicle rides | 4 |
| Synced enemy aggro (stand-ins are real targets) | 1 |
| Nameplates with distance fade | 1 |
| Ping, loss and bandwidth display in the F6 window | 1 |
| Synced weapon effects, limb damage and ragdolls | 2 |
| Chat channels: party, proximity, system | 2 |
| Ping wheel | 2 |
| Kick, ban and invite-only toggle | 2 |
| Shared map discovery and fast travel | 2 |
| Fair per-player XP and level curve | 2 |
| Reconnect after a disconnect | 2 |
| Settings menu: keybinds, nameplates, voice, UI scale | 2 |
| One-click crash report | 2 |
| First-time setup guide in the F6 window | 2 |
| Shared kill credit for quests and bounties | 3 |
| Companion commands for the owner | 3 |
| Radiation, chems and addictions on party frames | 3 |
| Holotape and terminal sharing | 3 |
| Synced radio: same song at the same moment (proposed for Phase 2) | 3 |
| Bobbleheads and magazines: shared by every player | 3 |
| Synced vendor stock and caps | 3 |
| Controller support for the co-op window | 3 |
| Co-op perk tab | 4 |
| Workshop attack and defense alerts | 4 |
| Two players in build mode at once, shared build limit | 4 |
| Party achievements and session summary | 4 |
| Host migration and party leader transfer | 4 |
| API for other mods to sync their data | 4 |
| Guest world suppression: guest AI, spawns, quest scripts and loot rolls off for host-owned things | 1 |
| Host-rolled loot, leveled and legendary spawns | 1 |
| Weapon fire events: shots, tracers, reloads and melee seen by everyone | 1 |
| Grenades, molotovs, missiles and explosions | 1 |
| NPC combat state: hostility, stagger, knockdown, crippled limbs | 1 |
| Time and weather broadcast from the host (basic) | 1 |
| Desync detector with auto-correct | 1 |
| Missing forms skipped and logged | 1 |
| Time and weather exact for everyone (one clock, one sky) | 2 |
| Placed mines, tripwires, traps and turrets | 2 |
| Active effects: chems, poison, fire, radiation on every actor | 2 |
| Activators: switches, buttons, elevators, lights, alarms | 2 |
| Physics objects and destructibles | 2 |
| Crime, bounties and hostility from guest actions | 2 |
| Cell resets, respawn timers and corpse cleanup on the host's clock | 2 |
| Player profile: level, SPECIAL, perks | 2 |
| Quest stage and objective mirroring | 2 |
| NPC voice lines heard by nearby players | 3 |
| Settlement simulation: settlers, happiness, supply lines, production, power | 4 |
| Downed and stimpak revive for every player, host included | 1 |
| Party wipe: respawn at the nearest settlement, dropping some caps | 1 |
| Host's save sent to joining guests, with progress bar | 1 |
| Character transplant onto the host's world | 1 |
| Save hygiene: no stand-ins or session flags in saves | 1 |
| Stay together: party plays in the host's area | 1 |
| Nothing pauses: Escape menu, Pip-Boy, menus, alt-tab, loading screens | 1 |
| No slow motion: VATS, Jet, Overdrive, kill cams | 1 |
| Areas only a guest has loaded: guest runs the actors, host referees and keeps the record | 2 |
| Container and corpse locks: one player at a time | 1 |
| Crafting bench locks: one player per bench | 2 |
| Party fast travel with a ready check (not on Survival) | 2 |
| Splitting up: one shared copy of every interior | 2 |
| Power armor basics: getting in and out, suit shown on the stand-in (proposed) | 2 |
| Scripted scenes: offer to teleport to the player who was moved | 3 |
| Healing a teammate: stimpak and RadAway (must-have) | 1 |
| Mod-list check on joining, with a warning that names the differences | 1 |
| Chems, food and water used on a teammate | 2 |
| Legendary drops rolled for each player | 2 |
| Kill feed and combat log | 2 |

## Hard problems and risks

The engine, not the network code, is the hard part: Fallout 4 assumes one player, and every system below has to be taught otherwise one hook at a time.

| Risk | Why it is hard | Mitigation | Severity |
| --- | --- | --- | --- |
| Game patches break the DLL | Bethesda patches (like the Nov 2025 Anniversary Update) move code; F4SE and Address Library lag days to weeks | Pin one runtime, refuse to load on others, keep all addresses in Address Library IDs, document the downgrade path | High |
| Papyrus scripts assume one player | Thousands of vanilla scripts call `Game.GetPlayer()` and check "is this the player" | Route quest-critical events through the host only; guests never run quest scripts locally; patch the worst offenders case by case | High |
| NPC AI fights the puppets | Non-owner copies of NPCs still try to path, react and attack | Disable AI on non-owned actors, drive them purely from snapshots, re-enable on ownership transfer | High |
| Cell loading and streaming | Each client only has nearby cells loaded; actors unload mid-fight | Ownership follows whoever has the cell loaded; host keeps authority over persistent references only | High |
| VATS and time scaling | VATS slows global time for one player | Replace slowdown with a real-time targeting mode in co-op (Phase 4) | Medium |
| Power armor, vertibirds, furniture | Actors enter special states the puppet system must mirror | Treat each as an explicit state in the avatar snapshot; add one at a time | Medium |
| Mod compatibility | Different load orders give different form IDs and world state | v1 expects identical load orders; the join screen compares them and warns about every difference | Medium |
| Crashes | Hooking engine internals crashes easily; crash in host ends the session | Crash logger in the build, soak tests with bots, guest crash never affects host save | Medium |
| Scope and burnout | F4MP and Fallout Together both stalled | Small MVP, public roadmap, contributor-friendly docs and tests | High |
| Legal and Nexus rules | Must not ship game assets or decompiled code | Original code only, reverse engineering limited to interop, no Bethesda files in the archive | Low |

## Roadmap and MVP

The MVP is "two friends walk out of Sanctuary and clear Concord together": invite, see each other, fight the same raiders, loot the same bodies. Everything else is a later phase, each ending at a gate that has to pass before the next starts. Durations assume one to two experienced developers working part time and are estimates.

1. **Phase 0, Foundations (about 3 weeks).** CommonLibF4 plugin skeleton that loads on 1.11.240, logging and crash capture, the game-agnostic networking core with unit tests, and a headless bot client. Gate: a bot connects to an in-game host over Steam and exchanges heartbeats.
2. **Phase 1, MVP: walk and fight together (about 3 months).** main-menu Co-op screen, Steam lobby, invites and Join Game, Steam relay transport (no port forwarding), join handshake with version and load-order check, host's difficulty applied to guests and locked (Survival's no fast travel, needs and save rules included), stand-ins that look like the real player (face, body, live gear) and move with real animations, never acting like NPCs, host-owned NPC sync, combat and death sync, containers, pickups and doors, guest character save, and the sync-first work from Sync coverage: guest world suppression, host-rolled loot and spawns, weapon fire, grenades and explosions, NPC combat state, a basic time and weather broadcast, and the desync detector; the host's save sent to joining guests with the character transplant and save hygiene; the stay-together rule; downed and revive for every player including the host, healing a teammate with a stimpak, and party-wipe respawn at the nearest settlement; nothing pauses (menus, Pip-Boy, alt-tab, VATS, Jet and kill cams). Gate: two players on two PCs clear Concord in a 30-minute session with no crash and no visible desync, and the desync detector logs nothing it could not correct.
3. **Phase 2, A real session (about 2 months).** Four players, enemy scaling by party size, NPC ownership handoff for split-up players, exact time and weather with the sleep vote, party fast travel with a ready check, faces, party HUD and chat, reconnect after a drop, quest stage mirroring, and the Phase 2 rows of Sync coverage (active effects, activators, physics and destructibles, crime, cell resets, player profile). Gate: a 2-hour, 4-player session survives one forced disconnect.
4. **Phase 3, Play the story (about 4 months).** Host quest sync, shared dialogue, host's companion, guests credited for quest objectives. Gate: the group completes the main quest through Diamond City without console commands.
5. **Phase 4, Fallout-specific systems (open-ended).** Co-op VATS, workshops and settlement building, power armor and vertibird polish, direct-IP mode for GOG and LAN. Gate: public beta on Nexus Mods.

*Diagram: The MVP ships after Phase 1, roughly four months in (roadmap · 5 phases, each closed by a gate)*

Each diamond is a gate: the next phase starts only once its test passes on real hardware.

## Next steps toward a prototype

The first decision is whether to build this as our own mod or to put the same effort into F4Multiplayer, which already does much of Phase 1 and 2. After that, Phase 0 can start immediately, because the networking core and bot client do not need the game to run.

- [ ] Decide: build an original mod, or contribute to F4Multiplayer (GPL-3.0, open to pull requests).
- [ ] Create a private GitHub repository for the project and connect it here.
- [ ] Scaffold the repo: CMake/vcpkg layout, F4SE plugin entry point that only logs "loaded", CI that builds the DLL on Windows.
- [ ] Build the game-agnostic core first: message schema, Steam/ENet transport interface, entity registry, ownership and snapshot interpolation, with unit tests and a headless bot.
- [ ] Set up the test rig on your PC: Steam Fallout 4 on 1.11.240, F4SE 0.7.9, Address Library, Mod Organizer 2, Visual Studio 2022, plus a second PC or a friend with the game for two-player tests.
- [ ] First in-game milestone: the host sees a guest's puppet standing in Sanctuary and following them around.

## Sources

- [F4Multiplayer on GitHub](https://github.com/Jolley71717/F4Multiplayer) and [fork with fuller README](https://github.com/replete/F4Multiplayer)
- [GameTree: Fallout 4 multiplayer mod status 2026](https://gametree.me/blog/fallout-4-multiplayer-mod/)
- [CoOp:Anything: Fallout 4 co-op projects compared](https://coopanything.app/games/fallout-4/)
- [Commonwealth Online on Nexus Mods](https://www.nexusmods.com/fallout4/mods/107542)
- [TiltedEvolution project metadata](https://awesome.ecosyste.ms/projects/github.com%2Ftiltedphoques%2FTiltedEvolution)
- [Nexus Mods: Fallout 4 Anniversary Update](https://www.nexusmods.com/solarpunk/news/15400)

Sync timings, bandwidth and phase durations are design estimates, not measurements.
