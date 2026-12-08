# Dark Forces Remaster: engine map

Target: `khonsu_Shipping_Steam_x64.exe`, 5,284,864 bytes, x64, PE timestamp `0x663083B1`,
image base `0x140000000`. `.text` is not packed.

**Confidence.** Everything here comes from static analysis (Ghidra 12.1.4 decompilation and
listings). **Nothing has been run or hooked in a live game.** Function and field names are
ours (they follow TheForceEngine where the code matches); the binary has no symbols for them.
Items marked *inferred* are interpretations that need a runtime check.

Addresses below are RVAs (`VA - 0x140000000`). Byte patterns and typed function pointers are
in [`src/sdk/df_offsets.h`](../src/sdk/df_offsets.h), layouts in
[`src/sdk/df_types.h`](../src/sdk/df_types.h). Decompiled evidence for any symbol is the
function at `0x140000000 + RVA`.

## Reproducing

```powershell
$env:JAVA_HOME = "C:\Program Files\Java\jdk-21.0.10"
$gh  = "E:\ghidra_12.1.4_PUBLIC_20260921\ghidra_12.1.4_PUBLIC\support\analyzeHeadless.bat"
$exe = "E:\SteamLibrary\steamapps\common\STAR WARS Dark Forces Remaster\khonsu_Shipping_Steam_x64.exe"
$prj = "$env:LOCALAPPDATA\Temp\df_ghidra"
& $gh $prj DFRemaster -import $exe                      # once
foreach ($s in "DumpDecomp.java", "DumpAsm.java") {
  & $gh $prj DFRemaster -process khonsu_Shipping_Steam_x64.exe -noanalysis -readOnly `
        -scriptPath .\re -postScript $s "$prj\dump"
}
python re\gen_offsets.py $exe "$prj\dump"               # writes src/sdk/df_offsets.h
python re\verify_patterns.py $exe                       # must print ALL UNIQUE AND CORRECT
```

## Calling rules (read first)

- Win64 ABI everywhere. Arguments 5+ go on the stack as usual.
- There are **two game-relevant threads**. The KEX main thread runs the frame
  (`KexGameTick`). The Dark Forces **game thread** runs the simulation as cooperative
  **fiber tasks**. They run in lockstep through `g_frameSync` (`66EB8C`).
- Anything that creates objects, moves them between sectors, sends messages or spawns
  projectiles must run **on the game thread inside a task**. INF handlers can switch
  fibers, so a call may not return immediately.
- Safe hook for per-tick co-op work: `PlayerUpdateMovement` (`C11E0`) or
  `PlayerUpdateActions` (`C2B00`). Both are called only from the player task, only while
  a level is running. *Inferred:* the exact call rate relative to rendered frames.
- At the entry of `KexGameTick` (`11BDB0`) the game thread is idle, so plain memory reads
  and writes are race-free there. Do not call message or task functions from it.
- `src/game/engine_interface.h` says gameplay calls happen on the "Jedi main thread".
  That thread is the **game thread**, not the KEX main thread.
- Task bodies (`*Task`) are infinite fiber loops. Hooking their entry only fires once.

## 1. Loop, state, tasks

| What | RVA |
|---|---|
| `KexGameTick(this)` (vtable slot 6, vtable at `408450`) | `11BDB0` |
| Game thread main loop | `A2900` |
| Task dispatch | `DE9B0` |
| `g_paused` u8 | `54C8D6` |
| `g_gameMode` (1 = mission running, 3 = not) | `487A98` |
| `g_curTick` (144/s), `g_deltaTime` (16.16 s) | `55EAB4`, `55F09C` |

"In level and simulating" = `g_gameMode == 1 && !g_paused && g_playerObject`.

Task node: `+8` fiber, `+0x10` function, `+0x18` id, `+0x48` user data, `+0x50` next tick,
`+0x80` sleeping. Message globals `648A68..648A90`. Message ids are in `df::sdk::Msg`.

## 2. Level lifecycle

- `MissionTask` (`A09E0`): creates tasks (`9F0F0`), `LevelLoad(name)` (`99BD0`), sets
  mode 1, sleeps until the mission ends, sets mode 3, cleanup (`9F8F0`), unload (`9C5C0`).
- Hook `LevelLoad` (post) to (re)build per-level tables; hook `MissionCleanup` (pre) to
  drop every cached pointer. All level objects come from the level allocator.
- `g_levelName` `55F0A0`, `g_levelIndex` `707918` (1-based), `g_levelCount` `70791C`.
- Agent records at `487AA0`, stride `0x37`, index `g_agentIndex`. `difficulty` (`+0x28`,
  signed byte) filters which `.O` objects load, so all peers must match it before loading.
- **Level warp** (what the level cheat does in `A1130`): `LevelSelect(n); g_endMission = 1;`.
  *Inferred:* that this reaches level `n` with no menu in between. Test it first.
- `g_endMission` `7002E9`, `g_missionCompleted` `55F187`, `g_abortToMenu` `7002E8`.
- Goals: `g_goals` u8[20] `55F030` (0-9 TRIG, 10-19 ITEM); `MissionGoalComplete` `999D0`.
  Hook it to share objectives. Special sectors: complete `55EC50`, boss `55EC68`,
  mohc `55EC70`.

## 3. Player

`g_playerObject` `5682A0` (a `SecObject*`, read by about 65 functions). Eye position
`55E9A0/A4/A8`, which AI aims at. Inventory is separate globals; `PlayerInfo` overlays the
block at `5681C0`. Also: pistol `487DEF`, thermal `487DEE`, mine `487DF6`, lives `487E6C`,
current weapon `487ECC`, night vision `56824D`, mask worn `56824C`.

Position writes (teleport, as `warp x z` at `A4730` does): set `obj->pos`, `g_playerYPos`,
call `SectorAddObject` and `PlayerSetSector`. Yaw: write both `g_playerYaw` and `obj->yaw`.
Velocity `568244/234/23C`, frame move delta `568290/298`.

### Damage, death, respawn

- `PlayerApplyDamage(healthFx, shieldFx, playSound)` (`C3120`). On death it sets
  `g_playerDead` and calls `PlayerDie` (`C0090`).
- `PlayerTask` (`C0A40`): when dead and input `& 0x840` is pressed:
  - no lives or no safe spot: health = shields = 100, dead = 0, `g_endMission = 1`
    with completed = 0 (**mission fail**);
  - else lives--, move to `*g_safeSpot` (`705E08`), invulnerable for `0x1B0` ticks.
- `PlayerRespawnFromDeathMenu` (`170210`) is a **second, separate** path from the KEX menu.
- Co-op respawn: the fail branch is inline in the fiber, so there is no function to
  replace. Two options: hook `PlayerUpdateMovement`, and while dead clear the fire/use
  bits in `g_inputBits` and respawn yourself (clear `g_playerDead`, restore health,
  `PlayerResetMotion`, set position and sector); and hook `170210`. *Inferred:* that this
  fully restores weapon and camera state (`PlayerTask` also calls `F43B0`).

## 4. Objects, sectors, sprites

- Sectors: `g_sectors` `55F0E8` (array of `RSector`, stride `0xD0`), `g_sectorCount` `55F0E0`.
- `objectList` has `objectCapacity` slots with null holes; `objectCount` is the number used.
- Create a remote player marker (game thread, after level load):

```cpp
// resolve first: WaxLoad has no arguments and reads g_filePath
if (FileResolve("STORMFIN.WAX", "spr\\", g_filePath) & 0xFF) {
    Wax* wax = WaxLoad();                 // level lifetime, not cached: load once per level
    SecObject* o = ObjectAllocate();
    ObjectSetWax(o, wax);
    o->pos = p;
    SectorAddObject(SectorWhich3D(p.x, p.y, p.z), o);   // check for null sector
}
```

  An object with no logic runs no code. Move it by writing `pos` and calling
  `SectorAddObject` when the sector changes; remove with `ObjectFree`. `SectorAddObject`
  can fire INF enter/leave events (`entityMask` filtering applies).
- `sprites.gob` contains `STORMFIN.WAX`, `COMMANDO.WAX`, `BOBAFETT.WAX`, `CRIX.WAX`.
- Load sprites right after `LevelLoad`: `WaxLoad` also registers cell textures, and a late
  load has not been tested.

## 5. INF: triggers, elevators, use

- `SectorSendMessage(sector, msg, entity, event)` `D4CC0`;
  `WallSendMessage(wall, msg, entity, event)` `EF3D0`.
- Use key: `PlayerUse` (`C2EC0`) sends msg 7 with event `0x10` to the current sector and
  `0x20` to adjoined ones, and nudges walls. Hook it, or hook the two send functions and
  filter on `entity == g_playerObject`, to replicate activations.
- Elevators: allocator `g_elevators` `67AAE8` (iterate `head`, `next`; do **not** touch
  `iter`). Allocation order is the INF parse order, so the index is a stable network id
  for the same level. `ElevatorGotoStop` `78E80`, start `791B0`, position update `77780`.
- Key doors: `ElevatorHandleMessage` (`778D0`) checks `elev->key` against the **local**
  key globals. Shared keys therefore only need the key bytes set on every peer.
- Triggers: `Trigger` built by `E0800`; task `E0C30` forwards `msg`/`arg1`/`arg2` to
  every `TriggerTarget`.
- The string `dispatch_message` (`76560`) belongs to the actor dispatcher, not INF.

## 6. Items

- `SectorCollectItems(sector)` (`D5050`) is called from player movement; for each touched
  item it sets `g_msgEntity` and calls `ObjectSendMessage(item, 0x18, nullptr)`.
- `ItemTask` (`91D80`) applies the pickup if the collector has `kPlayer` and is alive,
  then sets `worldWidth = 0` and deletes the logic (which frees the object).
- Weapon stay / shared keys: hook `ObjectSendMessage` and act on `msg == 0x18`. Read the
  `ItemLogic` **before** calling the original, since the object may be freed afterwards.
  For weapon stay, `LogicDelete` is the point where the item disappears.
- `ItemSpawn(itemId)` (`92E60`) builds an item object; add it with `SectorAddObject`.

## 7. Enemies and AI

- Generic actors: `ActorDispatch` list `g_actors` `67A718`, task `75730`, current one in
  `g_currentActor` `55E1C0`. `LogicType` 1-8 are bosses and specials with their own tasks.
- Stable network id: right after `LevelLoad`, walk sectors in order, then object slots, and
  number every object with a logic of type 0..8. Deterministic for equal level and
  difficulty. Build it once; objects move between sectors later.
- Damage an enemy from inside a task: msg `0x16` (`g_msgEntity` = `ProjectileLogic*`),
  `0x17` (arg1 damage, arg2 force, position `55E6B8/BC/C0`) or `0xC` (kill), via
  `ObjectSendMessage(obj, msg, ActorHandleMessage)`. HP is `DamageModule::hitPoints`.
- Host retargeting: AI code reads `g_playerObject`, the eye position and `g_playerDead`
  directly, so there is no single "choose target" function. Swapping those globals
  around an actor update is *inferred* to work and has these hazards:
  - melee in `D7AD0` / `D81A0` calls `PlayerApplyDamage` directly, which would hit the
    **local** player while the pointer is swapped (hook it and redirect);
  - `ActorTask` is one fiber loop over all actors, so hook the per-module functions or
    `ActorIsPlayerVisible` (`7B8A0`), not the task;
  - always restore the globals before anything yields.
  - Other readers: Kell `940C0/943E0`, welder `FE790`, turret `E0F40/E1710`, generator
    `7C3D0`, Boba `68B60/69070`, dark troopers `B2BA0..B91D0`.
- Client AI suppression: freeing or sleeping the AI tasks is untested. The least invasive
  option is hooking module functions on clients and applying host snapshots.
  Generators use RNG, so clients must suppress them too.

## 8. Weapons, projectiles, explosions

- `ProjectileCreate(type, sector, x, y, z, source)` `CBAE0`, then
  `ProjectileSetDirection(p, pitch, yaw)` `CE1C0`. Weapons set `excludeObj` = shooter.
- Hook `ProjectileCreate` and filter `source == g_playerObject` to replicate shots.
- Damage source is `ProjectileLogic::source`; damage is halved for the same faction.
- `EffectSpawn(type, sector, x, y, z, exclude)` `7D890` (type -1 = none).
- Weapon task `F3AF0`; per-weapon fire function table at `3C4EA0`; current `WeaponInfo*`
  at `6497C0`; info array `709200`, stride 200, ammo pointer at `+0xA8`.

## 9. HUD, sound, console

- Custom HUD line:

```cpp
strncpy(g_hudText, text, 0x50 - 1);
g_hudTextExpireTick = g_curTick + 0x480;
g_hudTextPriority = 0;
g_hudTextDirty = 1;
```

- `HudMessage(id)` `919E0`, `SoundPlay` `DC5E0`, `SoundPlayAt` `DCC50`.
- Console: handlers read arguments with `ConsoleArgc` (`12F250`) / `ConsoleArgv`
  (`12F2D0`); `warp x z` is `A4730`.
- `g_modLoaded` `55F119` disables achievements.

## Custom missions (GOB archives)

- Search table: 8 slots of `GobArchive*` at `55E3D0`, searched in order. Slot 0 is the `-u<file>.gob`
  archive; the rest are the shipped ones. Names and reload flags are at `488FB0`, stride 16.
- `-u` is only read at start-up, which is why the launch option was needed. The mod does the same from
  the main menu: write the path to the buffer at `55E410`, open it with `8EF20`, put it in slot 0, set
  `g_modLoaded`, refresh the sound cache and reload the level list (`7F8B0`, arrays at `707920`,
  `707928`, `707930`).
- Files are addressed as `>GOB<slot>FILE<index>>name`. The sound cache stores that string, so after
  changing an archive call `DB6A0` (looks every cached sound up again by name). Without it the game
  crashes in `76A80` the next time such a sound is loaded. The engine's own reload (`76660`) does this.

## Not determined

- How to **register or execute** a KEX console command.
- A single AI "acquire target" function (there appears to be none).
- Meaning of every `_x` field in `df_types.h`; elevator type names 0..10.
- The full `WeaponInfo` layout, 3DO and FME layouts.
- Whether the hooks suggested above behave as expected at runtime.
- Offsets apply to this exact build. The patterns may survive a patch; struct offsets and
  globals must be rechecked after one.
