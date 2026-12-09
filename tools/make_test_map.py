#!/usr/bin/env python3
"""Builds a tiny Dark Forces mission for testing the co-op mod.

    python tools/make_test_map.py [output folder]

TESTMAP.gob   one-level custom map, picked from the lobby (copy it to <game>/df_maps).
              Completing it takes everybody back to the lobby.
TESTCAMP.gob  the same level without JEDI.LVL. Start the game with -uTESTCAMP.gob and it
              replaces mission 1, so completing it advances to mission 2.
TESTDUO.gob   a two-mission custom campaign: the same room twice. Completing the first
              mission carries on with the second, then everybody returns to the lobby.

Layout (north is up). The player starts facing north: step BACK to finish the mission.

    +-----------------+
    |   stormtrooper  |   room B
    |  mouse droid    |
    +------[door]-----+
    |  rifle  medkit  |   room A
    |      start      |
    +-----[ exit ]----+
"""

import struct
import sys
from pathlib import Path

TEXTURES = ["IWSECB2.BM", "IF1.BM", "IPSEC1.BM", "IDDOOR1.BM", "IPDTENGR.BM"]
WALL, FLOOR, CEILING, DOOR, PAD = range(len(TEXTURES))

# name, floor texture, ceiling height, light, wall texture, vertices (clockwise, seen from above)
SECTORS = [
    ("start", FLOOR, 16, 28, WALL,
     [(0, 0), (0, 32), (12, 32), (20, 32), (32, 32), (32, 0)]),
    ("exitpad", PAD, 12, 31, WALL, [(0, -10), (0, 0), (32, 0), (32, -10)]),
    ("testdoor", FLOOR, 12, 24, DOOR, [(12, 32), (12, 36), (20, 36), (20, 32)]),
    ("", FLOOR, 16, 28, WALL,
     [(0, 36), (0, 72), (32, 72), (32, 36), (20, 36), (12, 36)]),
    # Off-map machinery for the mission goal.
    ("relay", FLOOR, 4, 20, WALL, [(100, 0), (100, 4), (104, 4), (104, 0)]),
    ("complete", FLOOR, 4, 20, WALL, [(110, 0), (110, 4), (114, 4), (114, 0)]),
]
HIDDEN = {"relay", "complete"}


def level(name: str = "SECBASE") -> str:
    edges = {}
    for s, (*_, points) in enumerate(SECTORS):
        for w, a in enumerate(points):
            edges[a, points[(w + 1) % len(points)]] = (s, w)
    out = ["LEV 2.1", f"LEVELNAME {name}", f"PALETTE {name}.PAL", "MUSIC AVENGE.GMD",
           "PARALLAX 1024.0000 1024.0000", f"TEXTURES {len(TEXTURES)}"]
    out += [f"  TEXTURE: {name}" for name in TEXTURES]
    out.append(f"NUMSECTORS {len(SECTORS)}")
    for s, (name, floor, height, light, wall, points) in enumerate(SECTORS):
        out += [f"SECTOR {s}", f"  NAME     {name}", f"  AMBIENT  {light}",
                f"  FLOOR TEXTURE     {floor}    0.00    0.00  2", "  FLOOR ALTITUDE     0.00",
                f"  CEILING TEXTURE   {CEILING}    0.00    0.00  2",
                f"  CEILING ALTITUDE -{height}.00", "  SECOND ALTITUDE   0.00",
                "  FLAGS 0 0 0", "  LAYER 0", f"  VERTICES {len(points)}"]
        out += [f"    X: {x}.00     Z: {z}.00" for x, z in points]
        out.append(f"  WALLS {len(points)}")
        for w, a in enumerate(points):
            b = points[(w + 1) % len(points)]
            other, mirror = edges.get((b, a), (-1, -1))
            tex = f"{wall}   0.00   0.00   0"
            # The face of a closed door is the upper texture of the walls leading into it.
            leads_to_door = other >= 0 and SECTORS[other][0] == "testdoor"
            top = f"{DOOR}   0.00   0.00   0" if leads_to_door else tex
            flags = 1024 if name in HIDDEN else 0  # 1024: not drawn on the automap
            out.append(f"    WALL LEFT: {w}  RIGHT: {(w + 1) % len(points)}  MID: {tex}  "
                       f"TOP: {top}  BOT: {tex}  SIGN: -1  0.00  0.00  ADJOIN: {other}  "
                       f"MIRROR: {mirror}  WALK: {other}  FLAGS: {flags} 0 0  LIGHT: 0")
    return "\r\n".join(out) + "\r\n"


def thing(kind, data, x, z, yaw, *body) -> str:
    head = (f"    CLASS: {kind:<7} DATA: {data}   X: {x:.2f} Y: 0.00 Z: {z:.2f} "
            f"PCH: 0.00 YAW: {yaw:.2f} ROL: 0.00 DIFF: 1")
    return "\r\n".join([head, "        SEQ", *(f"            {line}" for line in body),
                        "        SEQEND"])


def objects(name: str = "SECBASE") -> str:
    things = [
        thing("SPIRIT", 0, 16, 10, 0, "LOGIC:     PLAYER", "EYE:       TRUE"),
        thing("FRAME", 0, 8, 20, 0, "LOGIC:     RIFLE"),
        thing("FRAME", 1, 24, 20, 0, "LOGIC:     MEDKIT"),
        thing("3D", 0, 9, 48, 0, "TYPE:      MOUSEBOT"),
        thing("SPRITE", 0, 16, 64, 180, "TYPE:      TROOP"),
    ]
    out = ["O 1.1", f"LEVELNAME {name}", "PODS 1", "    POD: MOUSEBOT.3DO",
           "SPRS 1", "    SPR: STORMFIN.WAX",
           "FMES 2", "    FME: IST-GUNI.FME", "    FME: IMEDKIT.FME",
           "SOUNDS 0", f"OBJECTS {len(things)}", *things]
    return "\r\n".join(out) + "\r\n"


# Same chain as the shipped SECBASE: trigger -> relay -> goal -> "complete" elevator.
INF = """INF 1.0
LEVELNAME secbase
items 4
item: sector  name: testdoor
  seq
    class: elevator door
  seqend
item: sector  name: exitpad
  seq
    class: trigger
    client: relay
      message: next_stop
    event_mask: 4
  seqend
item: sector  name: relay
  seq
    class: elevator move_floor
    stop: 0 hold
    stop: 1 0
      message: 1 complete complete 1
      message: 1 complete next_stop
    stop: 2 terminate
  seqend
item: sector  name: complete
  seq
    class: elevator move_floor
    stop: 55 hold
    stop: 56 2
    stop: 57 0
    stop: 57 complete
    speed: 0
  seqend
""".replace("\n", "\r\n")

GOALS = "GOL 1.0\r\n  GOAL: 0   TRIG: 1   # Reach the exit pad\r\n"

def level_list(*levels) -> str:
    """JEDI.LVL: one "title, file name, search paths" line per mission."""
    lines = [f"LEVELS {len(levels)}"]
    lines += [f"{title + ',':<20}{name},   L:\\LEVELS\\{name}\\;L:\\LEVELS\\;L:\\LEVELS\\BM-GEN\\;"
              f"L:\\LEVELS\\PALETTES\\;L:\\LEVELS\\BM-IMPER\\;L:\\LEVELS\\HOLDER\\"
              for title, name in levels]
    return "\r\n".join(lines) + "\r\n"


def mission(name: str):
    return [(f"{name}.LEV", level(name)), (f"{name}.O", objects(name)),
            (f"{name}.INF", INF.replace("LEVELNAME secbase", f"LEVELNAME {name.lower()}")),
            (f"{name}.GOL", GOALS)]


def gob(files) -> bytes:
    data, entries = bytearray(), []
    for name, content in files:
        raw = content.encode("ascii")
        entries.append((8 + len(data), len(raw), name))
        data += raw
    directory = struct.pack("<I", len(entries))
    directory += b"".join(struct.pack("<II13s", o, n, name.encode()) for o, n, name in entries)
    return b"GOB\n" + struct.pack("<I", 8 + len(data)) + bytes(data) + directory


def main() -> None:
    folder = Path(sys.argv[1] if len(sys.argv) > 1 else "build/testmap")
    folder.mkdir(parents=True, exist_ok=True)
    files = mission("SECBASE")
    (folder / "TESTMAP.gob").write_bytes(gob([("JEDI.LVL", level_list(("Co-op Test", "SECBASE"))), *files]))
    (folder / "TESTCAMP.gob").write_bytes(gob(files))
    titles = level_list(("First Room", "SECBASE"), ("Second Room", "TALAY"))
    (folder / "TESTDUO.gob").write_bytes(gob([("JEDI.LVL", titles), *files, *mission("TALAY")]))
    print(f"Wrote TESTMAP.gob, TESTCAMP.gob and TESTDUO.gob to {folder.resolve()}")


if __name__ == "__main__":
    main()
