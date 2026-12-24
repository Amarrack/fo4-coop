# DLC in a session

How WastelandParty treats the six official DLC (Automatron, Wasteland Workshop, Far Harbor,
Contraptions Workshop, Vault-Tec Workshop, Nuka-World). Built, not yet tested in a game.

## Record ids are matched by plugin name

Every record id starts with the number its plugin has in the load order of the game that
reads it. Two players with different DLC, or different Creation Club content, give the
same plugin different numbers, so the same Nuka-World gun has another id in each game.

The host's numbering is the session's. With the Welcome the host sends its whole plugin
list; a guest matches it to its own by file name and from then on turns every id it
receives into its own game's and every id it sends into the host's (`core/include/wp/load_order.h`,
`mapForms`). Ids made while playing (`FF......`) pass untouched. With identical load orders
nothing is done at all.

What a game doesn't have it can't show:

- An entry of a list (a piece of gear, an item in a container, a chem, a map marker) whose
  plugin the receiver lacks is left out; the rest of the list arrives.
- A message about one thing of a missing plugin (an enemy made from a DLC record, a DLC
  quest's stage) is not delivered, and not sent in the other direction.
- A partner standing in a DLC area the receiver lacks is shown as "in a DLC area you
  don't have".

The first session log line starting `guest: load orders:` says how many plugins were
renumbered and which each side lacks.

## Who may join: `dlc_rule` (the host's INI)

| value | rule |
| --- | --- |
| 0 (default) | Host and guest need the same DLC. A player who is turned away is told which DLC are missing, on screen. |
| 1 | A guest needs every DLC the host has and may have more. |
| 2 | Anyone may join; both players are told once what they will not see. |

## Far Harbor and Nuka-World

- The Commonwealth, the Island and Nuka-World are regions of their own. A party that goes
  down regroups in the region it fell in: at the nearest settlement owned there, else at
  Far Harbor's dock or at Nuka-Station (`dlc_respawn = 1`). Sanctuary stays the fallback in
  the Commonwealth.
- DLC settlements count as settlements: their workbenches are placed from records of
  their own (Far Harbor, Nuka-World Red Rocket, Vault 88, the Mechanist's Lair), which the
  respawn code now knows.
- A party frame says `[IN FAR HARBOR]` or `[IN NUKA-WORLD]` instead of `[ELSEWHERE]`
  when that partner is outdoors there and you are not.

## Automatron

A robot is built from object mods on the robot itself. The host tells them with the
robot's gear (`robot_parts = 1`), and a guest's copy is built the same through the
console (`amod` / `rmod`), so a robot made at the robot workbench, Ada and the Mechanist's
robots look alike on every screen.

## Record ids used

Read from the DLC's own files; the number in front depends on the load order and is
looked up by plugin name (`plugin/src/dlc.cpp`).

| what | file | id in the file |
| --- | --- | --- |
| The Island (worldspace) | DLCCoast.esm | 000B0F |
| DiMA's memories (worldspace) | DLCCoast.esm | 004EA4 |
| Far Harbor dock travel marker | DLCCoast.esm | 005C7C |
| Far Harbor settlement workbench record | DLCCoast.esm | 023A96 |
| Nuka-World (worldspace) | DLCNukaWorld.esm | 00290F |
| Nuka-World amphitheater / market (worldspaces) | DLCNukaWorld.esm | 052931 / 053C58 |
| Nuka-Station travel marker | DLCNukaWorld.esm | 00B8E6 |
| Nuka-World workbench records | DLCNukaWorld.esm | 047DFA, 00BE55 |
| Mechanist's Lair workbench record | DLCRobot.esm | 010222 |
| Vault 88 workbench record | DLCworkshop03.esm | 000819 |

## Not done yet

- The boat to the Island and the monorail to Nuka-World have not been looked at in a session: how the ride's scripted scene behaves with two players, and a party trip (everyone asked to come along).
- The rest of the mod list is not compared on joining.
- Nuka-World's raider outposts and Far Harbor's fog condensers ride on the settlement
  sync and have not been looked at on their own.
