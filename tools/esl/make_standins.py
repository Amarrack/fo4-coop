#!/usr/bin/env python3
"""Writes WastelandParty.esl: four blank stand-in characters, one per player slot.

The game crashed placing characters that the mod built at runtime, so the stand-ins
are real records the game loads itself. The plugin only changes their face and body
before placing them. Record layout follows the Fallout 4 plugin format (TES4 header,
a GRUP of NPC_ records, subrecords as type + u16 size + data).

    python tools/esl/make_standins.py dist/WastelandParty.esl
"""
import struct
import sys

FORM_VERSION = 131           # Fallout 4 record version
MASTER = b"Fallout4.esm\0"
HUMAN_RACE = 0x00013746      # HumanRace; the plugin replaces it with the player's race
TEMPLATE = 0x00020593        # generic settler: stats only come from it (not looks or AI)
FIRST_ID = 0x800             # light plugins use object ids 0x800..0xFFF
COUNT = 4                    # one per player slot


def sub(sig, data=b""):
    assert len(sig) == 4 and len(data) < 0x10000
    return sig + struct.pack("<H", len(data)) + data


def record(sig, form_id, payload, flags=0):
    return sig + struct.pack("<IIIIHH", len(payload), flags, form_id, 0, FORM_VERSION, 0) + payload


def group(label, records):
    body = b"".join(records)
    return b"GRUP" + struct.pack("<I4siHHHH", len(body) + 24, label, 0, 0, 0, 0, 0) + body


def acbs():
    flags = (
        (1 << 5)      # Unique
        | (1 << 7)    # PC Level Mult (level follows the player)
        | (1 << 23)   # No Activation/Hellos: no talking, no greetings
        | (1 << 25)   # Disable Combat
        | (1 << 29)   # Is Ghost: bullets pass through
        | (1 << 31)   # Invulnerable
    )
    template_flags = 1 << 1   # Use Stats only
    # flags, XP offset, level mult (x1000), calc min, calc max, disposition, template flags,
    # bleedout override, unused
    return struct.pack("<IhHHHhHHH", flags, 0, 1000, 1, 0, 35, template_flags, 0, 0)


def npc(index):
    local_id = (1 << 24) | (FIRST_ID + index)   # 01 = this file (it has one master)
    edid = f"WP_StandIn{index + 1}".encode() + b"\0"
    payload = b"".join([
        sub(b"EDID", edid),
        sub(b"OBND", struct.pack("<6h", -22, -14, 0, 22, 14, 128)),
        sub(b"ACBS", acbs()),
        sub(b"TPLT", struct.pack("<I", TEMPLATE)),
        sub(b"RNAM", struct.pack("<I", HUMAN_RACE)),
        sub(b"FULL", b"Co-op Player\0"),
        sub(b"DATA"),
        sub(b"DNAM", struct.pack("<HHHBB", 0, 0, 0, 0, 0)),
        sub(b"NAM5", struct.pack("<H", 0x00FF)),
        sub(b"NAM6", struct.pack("<f", 1.0)),
        sub(b"NAM7", struct.pack("<f", 0.0)),
        sub(b"NAM4", struct.pack("<f", 1.0)),
        sub(b"MWGT", struct.pack("<3f", 0.33, 0.33, 0.33)),
        sub(b"NAM8", struct.pack("<I", 2)),   # sound level: normal
    ])
    return record(b"NPC_", local_id, payload)


def header():
    payload = b"".join([
        sub(b"HEDR", struct.pack("<fiI", 1.0, COUNT, FIRST_ID + COUNT)),
        sub(b"CNAM", b"WastelandParty\0"),
        sub(b"SNAM", b"Stand-in characters for the WastelandParty co-op mod\0"),
        sub(b"MAST", MASTER),
        sub(b"DATA", struct.pack("<Q", 0)),
    ])
    return record(b"TES4", 0, payload, flags=0x1 | 0x200)  # master + light


def main():
    out = sys.argv[1] if len(sys.argv) > 1 else "WastelandParty.esl"
    data = header() + group(b"NPC_", [npc(i) for i in range(COUNT)])
    with open(out, "wb") as f:
        f.write(data)
    print(f"wrote {out}: {len(data)} bytes, {COUNT} stand-ins")


if __name__ == "__main__":
    main()
