# WastelandParty (working name)

2-4 player co-op for Fallout 4 on PC, as an F4SE plugin. Original code, GPL-3.0-or-later.

Design: [Fallout 4 Co-op Mod: Architecture and Design](https://claude.ai/artifact/4RDHWXiJ2MD4WbGsEKyjfH)

**Status: Phase 0 (foundations).** The networking core, tests and headless bot work.
The plugin loads into the game and can host or join a session from an INI file, sending
the player's position. Nothing is drawn in game yet: remote players appear in the log only.

## Layout

| Path | What |
| --- | --- |
| `core/` | Game-agnostic networking: wire protocol, transports, sessions, ownership, interpolation |
| `tests/` | Unit tests (doctest) incl. a real UDP handshake |
| `tools/bot/` | Headless bot that hosts or joins without the game |
| `plugin/` | F4SE plugin built on [CommonLibF4](https://github.com/libxse/commonlibf4) |
| `dist/` | Files that ship in the mod archive |

## Build and test the core (any OS)

```sh
cmake -S . -B build
cmake --build build -j
ctest --test-dir build --output-on-failure
```

Try a session with bots:

```sh
./build/tools/bot/wp_bot host --port 27015
./build/tools/bot/wp_bot join 127.0.0.1:27015 --name Alice
```

## Build the plugin (Windows)

Needs Visual Studio 2022 (C++ workload), Git and [xmake](https://xmake.io) 3.0+.

```bat
git clone --recurse-submodules <this repo>
cd <repo>
xmake build WastelandParty
```

Set `XSE_FO4_MODS_PATH` to your Mod Organizer 2 `mods` folder (or `XSE_FO4_GAME_PATH`
to the game folder) and xmake copies the DLL there.

## Phase 0 in-game test

Requirements: Steam Fallout 4 1.11.240, F4SE 0.7.9, Address Library for F4SE Plugins.

1. Install the built `WastelandParty.dll` into `Data/F4SE/Plugins/` and copy
   `dist/WastelandParty.ini` next to it. Set `mode = host`.
2. Launch through F4SE and load a save.
3. On the same or another PC run `wp_bot join <your-ip>:27015 --name Bot`.
4. A settler should appear next to you and walk circles around you: that is the bot.
   Check `Documents/My Games/Fallout4/F4SE/WastelandParty.log` for "spawning puppet" and
   "puppet for avatar" lines. If no settler appears, send that log.

This is the Phase 0 gate (over ENet/UDP; the Steam transport comes in Phase 1).

## What's next (Phase 1)

- Steam lobby, invites and Steam Networking Sockets transport
- Puppets: animation, equipment and the player's own face (currently a generic settler)
- Real game version and load-order hash in the handshake
- NPC snapshots, hit and death events wired to the game
- Host-assigned ids for runtime-created references
