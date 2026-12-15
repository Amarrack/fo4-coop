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

## Launcher

`launcher/` is `WastelandPartyLauncher.exe` (C#, .NET Framework 4.8, so players need no
runtime). The installer puts it next to `Fallout4.exe` and on the desktop. It:

1. finds the game and reads its runtime version from `Fallout4.exe`;
2. checks F4SE (`f4se_1_11_240.dll`), Address Library (`version-1-11-240-*.bin`) and
   High FPS Physics Fix (0.8.20+ for 1.11.240), and fetches whatever is missing or
   outdated from Nexus with the player's own account. Their authors forbid re-uploads,
   so we never bundle or mirror them;
3. updates WastelandParty itself once a public source is set (`NexusModId` or a public
   `GitHubRepo` in `%LOCALAPPDATA%\WastelandParty\launcher.json`); until then the
   installer is the update path;
4. enables `WastelandParty.esl` and starts the game through `f4se_loader.exe`.

Nexus login is "Log in with Nexus" (Nexus SSO, like Vortex: authorise in the browser,
Nexus sends the launcher a key) once Nexus registers the app and issues its slug
(`Sso.BuiltInSlug`, or `NexusSsoSlug` in `launcher.json` to test one). Until then, and as
a fallback, the player pastes a personal API key once. Either key is stored
DPAPI-encrypted, per Windows user.
Premium accounts download with no clicks. Free accounts click "Slow download" once per
file: the launcher borrows the `nxm://` handler only while it waits, then gives it back
to Vortex/MO2. Nexus allows personal keys for personal use; a public release needs the
app registered with Nexus for SSO login.
Log: `%LOCALAPPDATA%\WastelandParty\launcher.log`. Build: `dotnet build launcher -c Release`.

## In-game test

Requirements: Steam Fallout 4 1.11.240, F4SE 0.7.9, Address Library for F4SE Plugins.
Set `bAlwaysActive=1` under `[General]` in `Fallout4Custom.ini` so the game keeps
running when you alt-tab to start the bot.

1. Install `WastelandParty.dll` into `Data/F4SE/Plugins/` and copy
   `dist/WastelandParty.ini` next to it (leave `mode = off`).
2. Launch through F4SE, load a save, press **F6**, and click **Host game**.
3. Run `wp_bot join 127.0.0.1:27015 --name Bot --pattern tour` (same PC), or with
   your IP from another PC. The bot announces each pattern in the chat.
4. A stand-in named "Bot" should appear and move around you; its health shows in
   the party frames on the left.

Bot options: `--pattern circle|follow|wander|sneak|combat|teleport|tour` and
`--lag MS --jitter MS --loss PERCENT` for a bad connection.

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
