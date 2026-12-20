# WastelandParty (working name)

2-4 player co-op for Fallout 4 on PC, as an F4SE plugin. Original code, GPL-3.0-or-later.

Design: [docs/DESIGN.md](docs/DESIGN.md)

To-do list: [docs/ROADMAP.md](docs/ROADMAP.md), every phase with what it delivers and where each item stands.

Contributing: this repo is public. Read [docs/PUBLIC_REPO.md](docs/PUBLIC_REPO.md) for what must never be committed and the checks that enforce it.

**Status: Phase 1 (walk and fight together).** Two players can join over Steam, see each other in their
own gear with real animations, fight the same NPCs, share loot and revive each other. See the
roadmap for what is tested, what is built but untested, and what is left.

## Layout

| Path | What |
| --- | --- |
| `core/` | Game-agnostic networking: wire protocol, transports, sessions, ownership, interpolation |
| `tests/` | Unit tests (doctest) incl. a real UDP handshake |
| `tools/bot/` | Retired headless bot (not built or used for testing any more) |
| `plugin/` | F4SE plugin built on [CommonLibF4](https://github.com/libxse/commonlibf4) |
| `dist/` | Files that ship in the mod archive |

## Build and test the core (any OS)

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

The old headless bot in `tools/bot/` is retired: testing is done with two real
players. It is no longer built unless you pass `-DWP_BUILD_TOOLS=ON`.

## Build the plugin (Windows)

Needs Visual Studio 2022 (C++ workload), Git and [xmake](https://xmake.io) 3.0+.

```bat
git clone --recurse-submodules <this repo>
cd <repo>
xmake build WastelandParty
```

Set `XSE_FO4_MODS_PATH` to your Mod Organizer 2 `mods` folder (or `XSE_FO4_GAME_PATH`
to the game folder) and xmake copies the DLL there.

## Launcher

`launcher/` is `WastelandPartyLauncher.exe` (C#, .NET Framework 4.8, so players need no
runtime). It is the only way test builds ship (CI artifact `WastelandPartyLauncher`); the
old Inno Setup installer in `installer/` is no longer built. Put it anywhere and run it. It:

1. finds the game and reads its version from `Fallout4.exe`;
2. checks F4SE (`f4se_1_11_240.dll`), Address Library (`version-1-11-240-*.bin`) and
   High FPS Physics Fix (0.8.20+ for 1.11.240). Their authors only allow downloads from
   Nexus, so for each missing one it opens the Nexus page and shows step-by-step install
   directions, with an "Install from my Downloads" shortcut that unpacks the file the
   player downloaded. It never downloads, bundles or mirrors them;
3. carries its own copy of WastelandParty (CI embeds `installer/stage/Data`) and installs
   it whenever the game's copy is a different build; a public `GitHubRepo` in
   `%LOCALAPPDATA%\WastelandParty\launcher.json` adds release updates later;
4. enables `WastelandParty.esl` and starts the game through `f4se_loader.exe`.

Log: `%LOCALAPPDATA%\WastelandParty\launcher.log`. Build: `dotnet build launcher -c Release`
(run after CI's staging step to embed the mod).

## In-game test

Requirements: Steam Fallout 4 1.11.240, F4SE 0.7.9, Address Library for F4SE Plugins.
Set `bAlwaysActive=1` under `[General]` in `Fallout4Custom.ini` so the game keeps
running when you alt-tab.

1. Install `WastelandParty.dll` into `Data/F4SE/Plugins/` and copy
   `dist/WastelandParty.ini` next to it (leave `mode = off`).
2. Launch through F4SE, load a save, press **F6**, and click **Host game**.
3. On the second player's PC, do the same and click **Join game** (Steam invite
   or your IP).
4. Each player's stand-in should appear for the other; health shows in the party
   frames on the left.

The log is `Documents/My Games/Fallout4/F4SE/WastelandParty.log`. It lists which
animation variables the game has (`anim float ... found/MISSING`) and what the
game's Steam DLL supports (`co-op steam:` lines).

`mode = host` or `mode = join` in the INI still starts a session automatically
when a save loads.

## What's next (Phase 1)

- Steam lobby, invites and Steam relay transport (shaped by the `co-op steam:` log)
- Guests switched to the host's difficulty automatically (now a warning)
- Puppets: equipment and the player's own face (currently a generic settler)
- Real game version and load-order hash in the handshake
- NPC snapshots, hit and death events wired to the game
- Host-assigned ids for runtime-created references
