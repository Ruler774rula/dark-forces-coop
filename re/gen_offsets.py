#!/usr/bin/env python3
"""Generate src/sdk/df_offsets.h from the symbol table below.

Usage: python re/gen_offsets.py <game.exe> <ghidra_dump_dir>

<ghidra_dump_dir> must hold the asm/*.s listings written by re/DumpAsm.java.
The exe is only read. Standard library only.

A pattern is built from whole instructions. Every rel32 / RIP-relative disp32
is masked. A pattern is grown until it matches exactly once in .text.
Run re/verify_patterns.py afterwards: it re-checks the header on its own.
"""
import os
import re
import struct
import sys

IMAGE_BASE = 0x140000000

# (name, VA, return type, parameters, comment)
FUNCTIONS = [
    # --- loop / threading / tasks
    ("KexGameTick", 0x14011BDB0, "std::uint64_t", "void* self", "KEX main thread, once per frame; game thread idle at entry"),
    ("GameThreadMain", 0x1400A2900, "void", "", "Dark Forces game thread loop (runs once)"),
    ("TaskDispatch", 0x1400DE9B0, "void", "void* rootList", "runs all due tasks (fibers) on the game thread"),
    ("TaskCreateSub", 0x1400DED40, "std::int32_t", "void* taskFunc", "returns task id"),
    ("TaskFree", 0x1400DEF90, "void", "std::int32_t taskId", ""),
    ("TaskYield", 0x1400DEEA0, "void", "std::int32_t delayTicks", "only from inside a task"),
    ("TaskRunAndReturn", 0x1400DF270, "void", "std::int32_t taskId, std::int32_t msg", "only on game thread"),
    ("LevelAlloc", 0x1400A7E70, "void*", "std::size_t size", "level lifetime"),
    # --- mission / level
    ("MissionTask", 0x1400A09E0, "void", "", "level load, run, unload"),
    ("MissionTasksCreate", 0x14009F0F0, "void", "", ""),
    ("MissionCleanup", 0x14009F8F0, "void", "", "tasks freed here: drop all cached pointers"),
    ("LevelLoad", 0x140099BD0, "std::uint64_t", "const char* levelName, void* unused", "low byte = success"),
    ("LevelLoadObjects", 0x14009B390, "void", "const char* levelName", ".O parser"),
    ("LevelUnload", 0x14009C5C0, "void", "", ""),
    ("LevelSelect", 0x140080230, "void", "std::int32_t levelIndex1Based", "pair with endMission=1 to warp"),
    ("MissionComplete", 0x14009EF10, "void", "", ""),
    ("MissionGoalComplete", 0x1400999D0, "void", "void* unused, std::int32_t group, std::int32_t index", "group 0 TRIG, 1 ITEM"),
    # --- player
    ("PlayerTask", 0x1400C0A40, "void", "", "fiber body: do not replace"),
    ("PlayerUpdateMovement", 0x1400C11E0, "void", "", "per tick, in player task; preferred game-thread hook"),
    ("PlayerUpdateActions", 0x1400C2B00, "void", "", "per tick, right after movement"),
    ("PlayerProcessInput", 0x1400C3590, "void", "", "KEX main thread"),
    ("PlayerUse", 0x1400C2EC0, "void", "", "the use key (nudge)"),
    ("PlayerApplyDamage", 0x1400C3120, "void", "std::int32_t healthDmgFx, std::int32_t shieldDmgFx, bool playSound", "16.16"),
    ("PlayerDie", 0x1400C0090, "void", "", "called by PlayerApplyDamage"),
    ("PlayerRespawnFromDeathMenu", 0x140170210, "void", "", "second respawn path (KEX menu)"),
    ("PlayerResetMotion", 0x1400BFFA0, "void", "", ""),
    ("PlayerSetSector", 0x1400C4080, "void", "RSector* sector", ""),
    ("PlayerReadInfo", 0x1400C3390, "void", "const std::uint8_t* items32, const std::int32_t* ammo10", ""),
    ("PlayerRequestWeapon", 0x1400C2AA0, "void", "std::int32_t weaponId", ""),
    ("WeaponSetImmediate", 0x1400F4040, "void", "std::int32_t weaponId", ""),
    ("LevelFindSafeSpot", 0x14009C830, "SafeSpot*", "RSector* sector", ""),
    # --- objects / sectors / assets
    ("ObjectAllocate", 0x140073FA0, "SecObject*", "", ""),
    ("ObjectSetWax", 0x140074200, "void", "SecObject* obj, Wax* wax", "also fills worldWidth/Height if -1"),
    ("ObjectFree", 0x140074300, "void", "SecObject* obj", ""),
    ("ObjectAddLogic", 0x140073FF0, "void", "SecObject* obj, Logic* logic, std::int32_t type, std::int32_t taskId, void* cleanup", ""),
    ("LogicDelete", 0x1400740D0, "void", "Logic* logic", "frees the object if it was the last logic"),
    ("ObjectSendMessage", 0x140075060, "void", "SecObject* obj, std::int32_t msg, void* localFunc", "game thread, in task"),
    ("SectorAddObject", 0x1400D3E40, "void", "RSector* sector, SecObject* obj", "also moves between sectors; can fire INF"),
    ("SectorRemoveObject", 0x1400D3FA0, "void", "SecObject* obj", ""),
    ("SectorWhich3D", 0x1400D4030, "RSector*", "std::int32_t x, std::int32_t y, std::int32_t z", ""),
    ("SectorWhich2D", 0x1400D42F0, "RSector*", "std::int32_t x, std::int32_t z", ""),
    ("SectorPointInside", 0x1400D73C0, "std::uint8_t", "RSector* sector, std::int32_t x, std::int32_t z", ""),
    ("FileResolve", 0x140090410, "std::uint64_t", "const char* name, const char* dir, char* outPath", "low byte = found"),
    ("WaxLoad", 0x1400F0CE0, "Wax*", "", "reads path from g_filePath"),
    ("FrameLoad", 0x1400F1420, "void*", "", "reads path from g_filePath"),
    # --- INF
    ("SectorSendMessage", 0x1400D4CC0, "void", "RSector* sector, std::int32_t msg, SecObject* entity, std::uint32_t event", ""),
    ("WallSendMessage", 0x1400EF3D0, "void", "RWall* wall, std::int32_t msg, SecObject* entity, std::uint32_t event", ""),
    ("ElevatorTask", 0x140079310, "void", "", "fiber body"),
    ("ElevatorHandleMessage", 0x1400778D0, "void", "", "args in g_msg*; key check lives here"),
    ("ElevatorCreate", 0x140078930, "InfElevator*", "RSector* sector, std::int32_t type", ""),
    ("ElevatorAddStop", 0x140078DA0, "void", "InfElevator* elev, std::int32_t value", ""),
    ("ElevatorGotoStop", 0x140078E80, "void", "InfElevator* elev, std::int32_t stopIndex", ""),
    ("ElevatorStartMoving", 0x1400791B0, "void", "InfElevator* elev", ""),
    ("ElevatorUpdatePosition", 0x140077780, "std::uint64_t", "InfElevator* elev", ""),
    ("TriggerCreate", 0x1400E0800, "Trigger*", "std::int32_t type, void* sectorOrWall", ""),
    ("TriggerTask", 0x1400E0C30, "void", "", "fiber body"),
    # --- items
    ("ItemTask", 0x140091D80, "void", "", "fiber body; handles msg 0x18"),
    ("ItemCreateLogic", 0x140092690, "ItemLogic*", "SecObject* obj, void* unused, std::int32_t itemId", ""),
    ("ItemSpawn", 0x140092E60, "SecObject*", "std::int32_t itemId", "not yet in a sector"),
    ("SectorCollectItems", 0x1400D5050, "std::uint64_t", "RSector* sector", "sends msg 0x18 to touched items"),
    # --- actors
    ("ActorTask", 0x140075730, "void", "", "fiber body; all generic enemy AI"),
    ("ActorHandleMessage", 0x140076350, "void", "ActorDispatch* actor", ""),
    ("ActorCreate", 0x140075F20, "ActorDispatch*", "SecObject* obj, void** setupFunc", ""),
    ("ActorIsPlayerVisible", 0x14007B8A0, "std::uint64_t", "SecObject* obj, void* arg2, std::int16_t fov, std::int32_t dist", "reads player globals"),
    ("ActorLineOfSight", 0x14007B7C0, "std::uint64_t", "SecObject* a, SecObject* b", ""),
    ("ActorDamageFunc", 0x1400D8570, "std::int32_t", "ActorModule* module, void* moveModule", "generic enemy death"),
    ("ActorAttackFunc", 0x1400D7AD0, "std::int32_t", "ActorModule* module, void* moveModule", ""),
    ("ActorAttackFunc2", 0x1400D81A0, "std::int32_t", "ActorModule* module, void* moveModule", ""),
    ("GeneratorTask", 0x14007C3D0, "void", "", "fiber body"),
    # --- weapons / projectiles
    ("WeaponTask", 0x1400F3AF0, "void", "", "fiber body"),
    ("ProjectileCreate", 0x1400CBAE0, "ProjectileLogic*", "std::uint32_t type, RSector* sector, std::int32_t x, std::int32_t y, std::int32_t z, SecObject* source", ""),
    ("ProjectileSetDirection", 0x1400CE1C0, "void", "ProjectileLogic* proj, std::int16_t pitch, std::int16_t yaw", "angle14"),
    ("ProjectileMove", 0x1400CD140, "std::uint32_t", "ProjectileLogic* proj", ""),
    ("ProjectileHandleHit", 0x1400CE7E0, "std::uint64_t", "ProjectileLogic* proj, std::int32_t hit", ""),
    ("ProjectileTask", 0x1400CE970, "void", "", "fiber body"),
    ("EffectSpawn", 0x14007D890, "void", "std::int32_t effectType, RSector* sector, std::int32_t x, std::int32_t y, std::int32_t z, SecObject* exclude", "hit effect / explosion"),
    # --- HUD / sound / console
    ("HudMessage", 0x1400919E0, "void", "std::int32_t msgId", ""),
    ("SoundPlay", 0x1400DC5E0, "std::uint32_t", "std::uint32_t soundId", ""),
    ("SoundPlayAt", 0x1400DCC50, "void*", "std::int32_t soundId, std::int32_t x, std::int32_t y, std::int32_t z", ""),
    ("SoundLoad", 0x1400DB270, "std::uint32_t", "const char* name, std::uint16_t priority", ""),
    ("ConsoleArgc", 0x14012F250, "std::int32_t", "", "inside a console command handler"),
    ("ConsoleArgv", 0x14012F2D0, "const char*", "void* unused, std::int32_t index", ""),
    ("ConsoleCmdWarp", 0x1400A4730, "void", "", "teleport 'warp x z' handler"),
]

# (name, VA, C type, comment)
GLOBALS = [
    ("g_paused", 0x14054C8D6, "std::uint8_t", ""),
    ("g_gameMode", 0x140487A98, "std::int32_t", "1 = mission running"),
    ("g_curTick", 0x14055EAB4, "std::uint32_t", "144 per second"),
    ("g_deltaTime", 0x14055F09C, "std::int32_t", "16.16 seconds"),
    ("g_frameSync", 0x14066EB8C, "std::int32_t", "1 while game thread runs a frame"),
    ("g_currentTaskId", 0x140648A5C, "std::int32_t", ""),
    ("g_msg", 0x140648A68, "std::int32_t", ""),
    ("g_msgArg1", 0x140648A6C, "std::int32_t", ""),
    ("g_msgArg2", 0x140648A70, "std::int32_t", ""),
    ("g_msgEvent", 0x140648A84, "std::uint32_t", ""),
    ("g_msgTarget", 0x140648A88, "void*", ""),
    ("g_msgEntity", 0x140648A90, "SecObject*", ""),
    ("g_levelName", 0x14055F0A0, "char", "char[0x40]"),
    ("g_levelIndex", 0x140707918, "std::int32_t", "1-based"),
    ("g_levelCount", 0x14070791C, "std::int32_t", ""),
    ("g_levelNames", 0x140707928, "char**", ""),
    ("g_agentIndex", 0x14055E6C4, "std::int32_t", ""),
    ("g_agentRecords", 0x140487AA0, "AgentRecord", "array"),
    ("g_endMission", 0x1407002E9, "std::uint8_t", ""),
    ("g_missionCompleted", 0x14055F187, "std::uint8_t", ""),
    ("g_abortToMenu", 0x1407002E8, "std::uint8_t", ""),
    ("g_goals", 0x14055F030, "std::uint8_t", "u8[20]: 0-9 TRIG, 10-19 ITEM"),
    ("g_sectorCount", 0x14055F0E0, "std::int32_t", ""),
    ("g_sectors", 0x14055F0E8, "RSector*", "array base"),
    ("g_completeSector", 0x14055EC50, "RSector*", ""),
    ("g_bossSector", 0x14055EC68, "RSector*", ""),
    ("g_mohcSector", 0x14055EC70, "RSector*", ""),
    ("g_playerObject", 0x1405682A0, "SecObject*", ""),
    ("g_playerLogic", 0x140568250, "Logic", "SecObject* at +0x18"),
    ("g_eyeObject", 0x14055E9D0, "SecObject*", ""),
    ("g_eyePosX", 0x14055E9A0, "std::int32_t", "AI aims here"),
    ("g_eyePosY", 0x14055E9A4, "std::int32_t", ""),
    ("g_eyePosZ", 0x14055E9A8, "std::int32_t", ""),
    ("g_playerInfo", 0x1405681C0, "PlayerInfo", "overlay, see df_types.h"),
    ("g_health", 0x140568200, "std::int32_t", ""),
    ("g_shields", 0x140568204, "std::int32_t", "max 200"),
    ("g_battery", 0x140568208, "std::int32_t", "16.16, max 0x20000"),
    ("g_lives", 0x140487E6C, "std::int32_t", "max 9"),
    ("g_playerDead", 0x14056824F, "std::uint8_t", ""),
    ("g_deathTick", 0x140568248, "std::uint32_t", ""),
    ("g_invulnUntilTick", 0x1407083F4, "std::uint32_t", ""),
    ("g_safeSpot", 0x140705E08, "SafeSpot*", ""),
    ("g_playerYaw", 0x1405681FC, "std::int16_t", "angle14, authoritative"),
    ("g_playerPitch", 0x14070289C, "std::int32_t", "+-0x7ff"),
    ("g_playerRoll", 0x140702958, "std::int32_t", ""),
    ("g_playerYPos", 0x1405681BC, "std::int32_t", "write together with obj->pos.y"),
    ("g_playerMoveX", 0x140568290, "std::int32_t", ""),
    ("g_playerMoveZ", 0x140568298, "std::int32_t", ""),
    ("g_playerVelX", 0x140568244, "std::int32_t", ""),
    ("g_playerVelY", 0x140568234, "std::int32_t", ""),
    ("g_playerVelZ", 0x14056823C, "std::int32_t", ""),
    ("g_inputBits", 0x140708400, "std::uint32_t", "see InputBit"),
    ("g_curWeapon", 0x140487ECC, "std::int32_t", "see WeaponId"),
    ("g_ownPistol", 0x140487DEF, "std::uint8_t", ""),
    ("g_ownThermal", 0x140487DEE, "std::uint8_t", ""),
    ("g_ownMine", 0x140487DF6, "std::uint8_t", ""),
    ("g_filePath", 0x14055E410, "char", "path buffer used by loaders"),
    ("g_elevators", 0x14067AAE8, "Allocator*", "elements are InfElevator"),
    ("g_teleports", 0x140648AA0, "Allocator*", ""),
    ("g_actors", 0x14067A718, "Allocator*", "elements are ActorDispatch"),
    ("g_currentActor", 0x14055E1C0, "ActorDispatch*", ""),
    ("g_itemAssets", 0x140707CB0, "ItemAsset", "array indexed by ItemId"),
    ("g_hudText", 0x140707C20, "char", "char[0x50]"),
    ("g_hudTextExpireTick", 0x140707C74, "std::uint32_t", ""),
    ("g_hudTextPriority", 0x140707C70, "std::int32_t", ""),
    ("g_hudTextDirty", 0x14048981C, "std::int32_t", ""),
    ("g_modLoaded", 0x14055F119, "std::uint8_t", "disables achievements"),
    ("g_weaponTaskId", 0x140648DBC, "std::int32_t", ""),
    ("g_itemTaskId", 0x1406FF8E8, "std::int32_t", ""),
    ("g_elevatorTaskId", 0x14055E1C8, "std::int32_t", ""),
    ("g_triggerTaskId", 0x140708D70, "std::int32_t", ""),
    ("g_actorTaskId", 0x14067A65C, "std::int32_t", ""),
    ("g_projectileTaskId", 0x140708944, "std::int32_t", ""),
]


def load_text(path):
    data = open(path, "rb").read()
    pe = struct.unpack_from("<I", data, 0x3C)[0]
    nsec = struct.unpack_from("<H", data, pe + 6)[0]
    opt = struct.unpack_from("<H", data, pe + 20)[0]
    for i in range(nsec):
        o = pe + 24 + opt + i * 40
        if data[o:o + 8].rstrip(b"\0") == b".text":
            vsize, va, rsize, raw = struct.unpack_from("<IIII", data, o + 8)
            return data[raw:raw + min(vsize, rsize)], IMAGE_BASE + va
    raise SystemExit("no .text section")


LINE = re.compile(r"^([0-9a-f]{9}) ([0-9a-f]+)\s+([^;]*?)\s*(?:;(.*))?$")


def load_listings(dump):
    funcs = {}
    adir = os.path.join(dump, "asm")
    for name in os.listdir(adir):
        insns = []
        for line in open(os.path.join(adir, name), encoding="utf-8", errors="replace"):
            m = LINE.match(line.rstrip("\n"))
            if m:
                insns.append((int(m[1], 16), bytes.fromhex(m[2]), m[3]))
        funcs[int(name[:-2], 16)] = insns
    return funcs


def rel32_slots(addr, raw, text, funcs_text_end):
    """Offsets inside the instruction of disp32/rel32 fields that move between builds."""
    out = {}
    op = text.split()[0] if text else ""
    end = addr + len(raw)
    targets = [int(x, 16) for x in re.findall(r"0x(14[0-9a-f]{7})", text)]
    if (op.startswith("J") or op == "CALL") and len(raw) >= 5 and targets:
        out[len(raw) - 4] = targets[0]
        return out
    for t in targets:
        for off in range(1, len(raw) - 3):
            if struct.unpack_from("<i", raw, off)[0] == t - end:
                out[off] = t
    return out


def build(insns, start, text, min_len=14, max_len=160):
    """Grow a masked pattern from insns[start] until it is unique in .text."""
    toks, length = [], 0
    for i in range(start, len(insns)):
        addr, raw, asm = insns[i]
        if toks and addr != insns[start][0] + length:
            return None  # gap in listing
        masked = set()
        for off in rel32_slots(addr, raw, asm, None):
            masked.update(range(off, off + 4))
        toks += ["??" if k in masked else f"{b:02X}" for k, b in enumerate(raw)]
        length += len(raw)
        if length >= min_len:
            if count(toks, text) == 1:
                return toks
        if length > max_len:
            return None
    return None


def count(toks, text, limit=2):
    rx = re.compile(b"".join(b"." if t == "??" else re.escape(bytes([int(t, 16)])) for t in toks), re.S)
    n, pos = 0, 0
    while n < limit:
        m = rx.search(text, pos)
        if not m:
            break
        n, pos = n + 1, m.start() + 1
    return n


def main():
    exe, dump = sys.argv[1], sys.argv[2]
    text, _ = load_text(exe)
    funcs = load_listings(dump)

    fn_rows, errors = [], []
    for name, va, ret, params, note in FUNCTIONS:
        insns = funcs.get(va)
        toks = build(insns, 0, text) if insns else None
        if not toks:
            errors.append(f"function {name} {va:#x}: no unique pattern")
            continue
        fn_rows.append((name, va, ret, params, note, " ".join(toks)))

    wanted = {va for _, va, _, _ in GLOBALS}
    refs = {va: [] for va in wanted}
    for fva in sorted(funcs):
        for i, (addr, raw, asm) in enumerate(funcs[fva]):
            for off, target in rel32_slots(addr, raw, asm, None).items():
                if target in wanted:
                    refs[target].append((fva, i, off, len(raw)))

    gl_rows = []
    for name, va, ctype, note in GLOBALS:
        best = None
        # gameplay code only; shortest unique window wins
        for fva, i, off, ilen in [r for r in refs[va] if 0x140060000 <= r[0] < 0x140180000][:40]:
            toks = build(funcs[fva], i, text, min_len=10, max_len=64)
            if toks and (best is None or len(toks) < len(best[0])):
                best = (toks, off, ilen, funcs[fva][i][0])
        if not best:
            errors.append(f"global {name} {va:#x}: no unique reference ({len(refs[va])} refs)")
            continue
        gl_rows.append((name, va, ctype, note, " ".join(best[0]), best[1], best[2], best[3]))

    if errors:
        print("\n".join(errors))
    write_header(fn_rows, gl_rows)
    print(f"{len(fn_rows)}/{len(FUNCTIONS)} functions, {len(gl_rows)}/{len(GLOBALS)} globals")
    sys.exit(1 if errors else 0)


def write_header(fn_rows, gl_rows):
    out = [
        "// GENERATED by re/gen_offsets.py - edit the table there, not this file.",
        "// Target: khonsu_Shipping_Steam_x64.exe, 5,284,864 bytes, PE timestamp 0x663083B1.",
        "// RVA = VA - 0x140000000. Every pattern matches exactly once in .text",
        "// (check with re/verify_patterns.py). Static analysis only; see docs/engine-map.md.",
        "#pragma once",
        "",
        "#include <cstddef>",
        "#include <cstdint>",
        "",
        '#include "df_types.h"',
        "",
        "namespace df::sdk {",
        "",
        "inline constexpr std::uintptr_t kImageBase = 0x140000000ull;",
        "inline constexpr std::uint32_t kPeTimestamp = 0x663083B1u;",
        "",
        "// Function entry: the match address is the function address.",
        "struct Pattern {",
        "    const char* name;",
        "    const char* ida;",
        "    std::uint32_t rva;",
        "};",
        "",
        "// Global: address = match + instrLen + *(int32_t*)(match + dispOffset)",
        "struct DataPattern {",
        "    const char* name;",
        "    const char* ida;",
        "    std::uint32_t rva;       // RVA of the global",
        "    std::uint32_t dispOffset;",
        "    std::uint32_t instrLen;",
        "    std::uint32_t matchRva;  // where the pattern matches",
        "};",
        "",
        "inline std::uintptr_t resolveData(const std::byte* match, const DataPattern& p) {",
        "    std::int32_t disp = 0;",
        "    auto* d = reinterpret_cast<unsigned char*>(&disp);",
        "    for (int i = 0; i < 4; ++i) d[i] = static_cast<unsigned char>(match[p.dispOffset + i]);",
        "    return reinterpret_cast<std::uintptr_t>(match) + p.instrLen + disp;",
        "}",
        "",
        "// ---- function pointer types (Win64 ABI) " + "-" * 36,
        "namespace fn {",
    ]
    for name, va, ret, params, note, _ in fn_rows:
        out.append(f"using {name}_t = {ret} (*)({params});" + (f"  // {note}" if note else ""))
    out += ["} // namespace fn", "", "// ---- functions " + "-" * 62, "namespace pat {"]
    for name, va, *_, ida in fn_rows:
        out.append(f'inline constexpr Pattern {name}{{"{name}",\n    "{ida}", 0x{va - IMAGE_BASE:06X}}};')
    out += ["} // namespace pat", "", "// ---- globals " + "-" * 64, "namespace data {"]
    for name, va, ctype, note, ida, off, ilen, mva in gl_rows:
        out.append(f"// {ctype}" + (f" - {note}" if note else ""))
        out.append(f'inline constexpr DataPattern {name}{{"{name}",\n    "{ida}",\n'
                   f"    0x{va - IMAGE_BASE:06X}, {off}, {ilen}, 0x{mva - IMAGE_BASE:06X}}};")
    out += ["} // namespace data", "", "} // namespace df::sdk", ""]
    root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    os.makedirs(os.path.join(root, "src", "sdk"), exist_ok=True)
    with open(os.path.join(root, "src", "sdk", "df_offsets.h"), "w", newline="\n") as f:
        f.write("\n".join(out))


if __name__ == "__main__":
    main()
