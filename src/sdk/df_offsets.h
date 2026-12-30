// Runtime symbol patterns and offsets for Star Wars: Dark Forces Remaster (Steam x64).
// Target: khonsu_Shipping_Steam_x64.exe, 5,284,864 bytes, PE timestamp 0x663083B1.
// RVA = VA - 0x140000000. Every pattern matches uniquely in .text.
#pragma once

#include <cstddef>
#include <cstdint>

#include "df_types.h"

namespace df::sdk {

inline constexpr std::uintptr_t kImageBase = 0x140000000ull;
inline constexpr std::uint32_t kPeTimestamp = 0x663083B1u;

// Function entry: the match address is the function address.
struct Pattern {
    const char* name;
    const char* ida;
    std::uint32_t rva;
};

// Global: address = match + instrLen + *(int32_t*)(match + dispOffset)
struct DataPattern {
    const char* name;
    const char* ida;
    std::uint32_t rva;       // RVA of the global
    std::uint32_t dispOffset;
    std::uint32_t instrLen;
    std::uint32_t matchRva;  // where the pattern matches
};

inline std::uintptr_t resolveData(const std::byte* match, const DataPattern& p) {
    std::int32_t disp = 0;
    auto* d = reinterpret_cast<unsigned char*>(&disp);
    for (int i = 0; i < 4; ++i) d[i] = static_cast<unsigned char>(match[p.dispOffset + i]);
    return reinterpret_cast<std::uintptr_t>(match) + p.instrLen + disp;
}

// ---- function pointer types (Win64 ABI) ------------------------------------
namespace fn {
using KexGameTick_t = std::uint64_t (*)(void* self);  // KEX main thread, once per frame; game thread idle at entry
using GameThreadMain_t = void (*)();  // Dark Forces game thread loop (runs once)
using TaskDispatch_t = void (*)(void* rootList);  // runs all due tasks (fibers) on the game thread
using TaskCreateSub_t = std::int32_t (*)(void* taskFunc);  // returns task id
using TaskFree_t = void (*)(std::int32_t taskId);
using TaskYield_t = void (*)(std::int32_t delayTicks);  // only from inside a task
using TaskRunAndReturn_t = void (*)(std::int32_t taskId, std::int32_t msg);  // only on game thread
using LevelAlloc_t = void* (*)(std::size_t size);  // level lifetime
using MissionTask_t = void (*)();  // level load, run, unload
using MissionTasksCreate_t = void (*)();
using MissionCleanup_t = void (*)();  // tasks freed here: drop all cached pointers
using LevelLoad_t = std::uint64_t (*)(const char* levelName, void* unused);  // low byte = success
using LevelLoadObjects_t = void (*)(const char* levelName);  // .O parser
using LevelUnload_t = void (*)();
using LevelSelect_t = void (*)(std::int32_t levelIndex1Based);  // pair with endMission=1 to warp
using MissionComplete_t = void (*)();
using MissionGoalComplete_t = void (*)(void* unused, std::int32_t group, std::int32_t index);  // group 0 TRIG, 1 ITEM
using PlayerTask_t = void (*)();  // fiber body: do not replace
using PlayerUpdateMovement_t = void (*)();  // per tick, in player task; preferred game-thread hook
using PlayerUpdateActions_t = void (*)();  // per tick, right after movement
using PlayerProcessInput_t = void (*)();  // KEX main thread
using PlayerUse_t = void (*)();  // the use key (nudge)
using PlayerApplyDamage_t = void (*)(std::int32_t healthDmgFx, std::int32_t shieldDmgFx, bool playSound);  // 16.16
using PlayerDie_t = void (*)();  // called by PlayerApplyDamage
using PlayerRespawnFromDeathMenu_t = void (*)();  // second respawn path (KEX menu)
using PlayerResetMotion_t = void (*)();
using PlayerSetSector_t = void (*)(RSector* sector);
using PlayerReadInfo_t = void (*)(const std::uint8_t* items32, const std::int32_t* ammo10);
using PlayerRequestWeapon_t = void (*)(std::int32_t weaponId);
using WeaponSetImmediate_t = void (*)(std::int32_t weaponId);
using LevelFindSafeSpot_t = SafeSpot* (*)(RSector* sector);
using ObjectAllocate_t = SecObject* (*)();
using ObjectSetWax_t = void (*)(SecObject* obj, Wax* wax);  // also fills worldWidth/Height if -1
using ObjectFree_t = void (*)(SecObject* obj);
using ObjectAddLogic_t = void (*)(SecObject* obj, Logic* logic, std::int32_t type, std::int32_t taskId, void* cleanup);
using LogicDelete_t = void (*)(Logic* logic);  // frees the object if it was the last logic
using ObjectSendMessage_t = void (*)(SecObject* obj, std::int32_t msg, void* localFunc);  // game thread, in task
using SectorAddObject_t = void (*)(RSector* sector, SecObject* obj);  // also moves between sectors; can fire INF
using SectorRemoveObject_t = void (*)(SecObject* obj);
using SectorWhich3D_t = RSector* (*)(std::int32_t x, std::int32_t y, std::int32_t z);
using SectorWhich2D_t = RSector* (*)(std::int32_t x, std::int32_t z);
using SectorPointInside_t = std::uint8_t (*)(RSector* sector, std::int32_t x, std::int32_t z);
using FileResolve_t = std::uint64_t (*)(const char* name, const char* dir, char* outPath);  // low byte = found
using WaxLoad_t = Wax* (*)();  // reads path from g_filePath
using FrameLoad_t = void* (*)();  // reads path from g_filePath
using SectorSendMessage_t = void (*)(RSector* sector, std::int32_t msg, SecObject* entity, std::uint32_t event);
using WallSendMessage_t = void (*)(RWall* wall, std::int32_t msg, SecObject* entity, std::uint32_t event);
using ElevatorTask_t = void (*)();  // fiber body
using ElevatorHandleMessage_t = void (*)();  // args in g_msg*; key check lives here
using ElevatorCreate_t = InfElevator* (*)(RSector* sector, std::int32_t type);
using ElevatorAddStop_t = void (*)(InfElevator* elev, std::int32_t value);
using ElevatorGotoStop_t = void (*)(InfElevator* elev, std::int32_t stopIndex);
using ElevatorStartMoving_t = void (*)(InfElevator* elev);
using ElevatorUpdatePosition_t = std::uint64_t (*)(InfElevator* elev);
using TriggerCreate_t = Trigger* (*)(std::int32_t type, void* sectorOrWall);
using TriggerTask_t = void (*)();  // fiber body
using ItemTask_t = void (*)();  // fiber body; handles msg 0x18
using ItemCreateLogic_t = ItemLogic* (*)(SecObject* obj, void* unused, std::int32_t itemId);
using ItemSpawn_t = SecObject* (*)(std::int32_t itemId);  // not yet in a sector
using SectorCollectItems_t = std::uint64_t (*)(RSector* sector);  // sends msg 0x18 to touched items
using ActorTask_t = void (*)();  // fiber body; all generic enemy AI
using ActorHandleMessage_t = void (*)(ActorDispatch* actor);
using ActorCreate_t = ActorDispatch* (*)(SecObject* obj, void** setupFunc);
using ActorIsPlayerVisible_t = std::uint64_t (*)(SecObject* obj, void* arg2, std::int16_t fov, std::int32_t dist);  // reads player globals
using ActorLineOfSight_t = std::uint64_t (*)(SecObject* a, SecObject* b);
using ActorDamageFunc_t = std::int32_t (*)(ActorModule* module, void* moveModule);  // generic enemy death
using ActorAttackFunc_t = std::int32_t (*)(ActorModule* module, void* moveModule);
using ActorAttackFunc2_t = std::int32_t (*)(ActorModule* module, void* moveModule);
using GeneratorTask_t = void (*)();  // fiber body
using WeaponTask_t = void (*)();  // fiber body
using ProjectileCreate_t = ProjectileLogic* (*)(std::uint32_t type, RSector* sector, std::int32_t x, std::int32_t y, std::int32_t z, SecObject* source);
using ProjectileSetDirection_t = void (*)(ProjectileLogic* proj, std::int16_t pitch, std::int16_t yaw);  // angle14
using ProjectileMove_t = std::uint32_t (*)(ProjectileLogic* proj);
using ProjectileHandleHit_t = std::uint64_t (*)(ProjectileLogic* proj, std::int32_t hit);
using ProjectileTask_t = void (*)();  // fiber body
using EffectSpawn_t = void (*)(std::int32_t effectType, RSector* sector, std::int32_t x, std::int32_t y, std::int32_t z, SecObject* exclude);  // hit effect / explosion
using HudMessage_t = void (*)(std::int32_t msgId);
using AutomapDrawPlayer_t = void (*)();
using AutomapDrawLine_t = void (*)(std::int32_t x1, std::int32_t y1, std::int32_t x2, std::int32_t y2, std::uint8_t colorIndex);
using AutomapDrawCircle_t = void (*)(std::int32_t worldX, std::int32_t worldZ, std::int32_t worldRadius, std::uint8_t colorIndex);
using AutomapDrawDot_t = void (*)(std::int32_t worldX, std::int32_t worldZ, std::uint8_t colorIndex);
using SoundPlay_t = std::uint32_t (*)(std::uint32_t soundId);
using SoundPlayAt_t = void* (*)(std::int32_t soundId, std::int32_t x, std::int32_t y, std::int32_t z);
using SoundLoad_t = std::uint32_t (*)(const char* name, std::uint16_t priority);
using AudioPauseAll_t = void (*)();
using AudioResumeAll_t = void (*)();
using PlayerReadInput_t = void (*)();
using ConsoleArgc_t = std::int32_t (*)();  // inside a console command handler
using ConsoleArgv_t = const char* (*)(void* unused, std::int32_t index);
using ConsoleCmdWarp_t = void (*)();  // teleport 'warp x z' handler
} // namespace fn

// ---- functions --------------------------------------------------------------
namespace pat {
inline constexpr Pattern KexGameTick{"KexGameTick",
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B F9 48 8D 15 ?? ?? ?? ??", 0x11BDB0};
inline constexpr Pattern GameThreadMain{"GameThreadMain",
    "48 89 5C 24 10 48 89 74 24 18 48 89 7C 24 20 55 41 54 41 55 41 56 41 57 48 8D AC 24 20 F4 FF FF", 0x0A2900};
inline constexpr Pattern TaskDispatch{"TaskDispatch",
    "48 89 4C 24 08 53 48 83 EC 20 48 8B D9 48 8B 49 08", 0x0DE9B0};
inline constexpr Pattern TaskCreateSub{"TaskCreateSub",
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 83 3D ?? ?? ?? ?? 00", 0x0DED40};
inline constexpr Pattern TaskFree{"TaskFree",
    "40 53 41 56 48 83 EC 28 8D 59 FF 48 89 6C 24 40", 0x0DEF90};
inline constexpr Pattern TaskYield{"TaskYield",
    "48 89 5C 24 08 57 48 83 EC 20 4C 8B 05 ?? ?? ?? ??", 0x0DEEA0};
inline constexpr Pattern TaskRunAndReturn{"TaskRunAndReturn",
    "48 83 EC 28 48 89 5C 24 30 8D 59 FF 3B 1D ?? ?? ?? ??", 0x0DF270};
inline constexpr Pattern LevelAlloc{"LevelAlloc",
    "40 57 48 83 EC 20 48 8B F9 48 85 C9 75 08 33 C0 48 83 C4 20 5F C3 41 B9 43 01 00 00", 0x0A7E70};
inline constexpr Pattern MissionTask{"MissionTask",
    "40 56 41 56 41 57 48 83 EC 30 48 89 5C 24 50", 0x0A09E0};
inline constexpr Pattern MissionTasksCreate{"MissionTasksCreate",
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 33 ED 48 8D 0D ?? ?? ?? ??", 0x09F0F0};
inline constexpr Pattern MissionCleanup{"MissionCleanup",
    "48 83 EC 28 8B 0D ?? ?? ?? ?? 48 89 7C 24 20", 0x09F8F0};
inline constexpr Pattern LevelLoad{"LevelLoad",
    "48 89 4C 24 08 55 53 57 48 8D AC 24 40 FF FF FF", 0x099BD0};
inline constexpr Pattern LevelLoadObjects{"LevelLoadObjects",
    "48 8B C4 55 53 56 57 41 54 41 55 41 56 41 57 48 8D 68 A1 48 81 EC F8 00 00 00", 0x09B390};
inline constexpr Pattern LevelUnload{"LevelUnload",
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 E8 ?? ?? ?? ??", 0x09C5C0};
inline constexpr Pattern LevelSelect{"LevelSelect",
    "40 53 48 83 EC 50 48 63 D9 3B 1D ?? ?? ?? ??", 0x080230};
inline constexpr Pattern MissionComplete{"MissionComplete",
    "48 83 EC 58 80 3D ?? ?? ?? ?? 00 74 1A C6 05 ?? ?? ?? ?? 00", 0x09EF10};
inline constexpr Pattern MissionGoalComplete{"MissionGoalComplete",
    "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 4C 89 74 24 20 55 48 8D AC 24 60 FF FF FF", 0x0999D0};
inline constexpr Pattern PlayerTask{"PlayerTask",
    "40 53 48 83 EC 30 48 8B 0D ?? ?? ?? ?? 48 89 74 24 48", 0x0C0A40};
inline constexpr Pattern PlayerUpdateMovement{"PlayerUpdateMovement",
    "48 89 5C 24 20 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 40 48 8B 1D ?? ?? ?? ??", 0x0C11E0};
inline constexpr Pattern PlayerUpdateActions{"PlayerUpdateActions",
    "48 89 5C 24 08 57 48 83 EC 20 8B 15 ?? ?? ?? ??", 0x0C2B00};
inline constexpr Pattern PlayerProcessInput{"PlayerProcessInput",
    "40 56 48 83 EC 20 33 F6 B8 00 08 00 00 66 21 05 ?? ?? ?? ??", 0x0C3590};
inline constexpr Pattern PlayerUse{"PlayerUse",
    "40 53 48 83 EC 20 48 8B 05 ?? ?? ?? ?? 41 B9 10 00 00 00", 0x0C2EC0};
inline constexpr Pattern PlayerApplyDamage{"PlayerApplyDamage",
    "48 89 5C 24 20 57 41 56 41 57 48 83 EC 30", 0x0C3120};
inline constexpr Pattern PlayerDie{"PlayerDie",
    "48 83 EC 28 80 3D ?? ?? ?? ?? 00 74 2A B9 13 00 00 00", 0x0C0090};
inline constexpr Pattern PlayerRespawnFromDeathMenu{"PlayerRespawnFromDeathMenu",
    "40 53 48 83 EC 20 83 3D ?? ?? ?? ?? 00 C6 05 ?? ?? ?? ?? 00", 0x170210};
inline constexpr Pattern PlayerResetMotion{"PlayerResetMotion",
    "48 83 EC 28 33 C0 C7 05 ?? ?? ?? ?? 00 00 20 00", 0x0BFFA0};
inline constexpr Pattern PlayerSetSector{"PlayerSetSector",
    "48 89 5C 24 08 57 48 83 EC 20 80 3D ?? ?? ?? ?? 00 48 8B D9", 0x0C4080};
inline constexpr Pattern PlayerReadInfo{"PlayerReadInfo",
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 80 39 00", 0x0C3390};
inline constexpr Pattern PlayerRequestWeapon{"PlayerRequestWeapon",
    "48 83 EC 28 39 0D ?? ?? ?? ?? 74 40 8B 05 ?? ?? ?? ??", 0x0C2AA0};
inline constexpr Pattern WeaponSetImmediate{"WeaponSetImmediate",
    "48 83 EC 28 4C 8B 15 ?? ?? ?? ?? 33 D2 48 63 C1", 0x0F4040};
inline constexpr Pattern LevelFindSafeSpot{"LevelFindSafeSpot",
    "48 8B 15 ?? ?? ?? ?? 4C 8B D1 48 85 D2 74 52", 0x09C830};
inline constexpr Pattern ObjectAllocate{"ObjectAllocate",
    "48 83 EC 28 B9 98 00 00 00 E8 ?? ?? ?? ??", 0x073FA0};
inline constexpr Pattern ObjectSetWax{"ObjectSetWax",
    "45 33 C0 48 89 51 68 66 44 89 41 08 4C 8B CA", 0x074200};
inline constexpr Pattern ObjectFree{"ObjectFree",
    "48 89 5C 24 08 57 48 83 EC 20 48 8B D9 33 FF 48 8B 0D ?? ?? ?? ??", 0x074300};
inline constexpr Pattern ObjectAddLogic{"ObjectAddLogic",
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 56 41 57 48 83 EC 20 48 8B 99 80 00 00 00", 0x073FF0};
inline constexpr Pattern LogicDelete{"LogicDelete",
    "48 83 EC 28 80 3D ?? ?? ?? ?? 00 0F 85 ?? ?? ?? ?? 4C 8B 41 20", 0x0740D0};
inline constexpr Pattern ObjectSendMessage{"ObjectSendMessage",
    "48 89 5C 24 10 48 89 74 24 18 57 48 83 EC 20 48 8B 81 80 00 00 00", 0x075060};
inline constexpr Pattern SectorAddObject{"SectorAddObject",
    "48 89 5C 24 08 57 48 83 EC 20 48 8B 42 78", 0x0D3E40};
inline constexpr Pattern SectorRemoveObject{"SectorRemoveObject",
    "48 89 5C 24 08 57 48 83 EC 20 48 8B F9 33 C9", 0x0D3FA0};
inline constexpr Pattern SectorWhich3D{"SectorWhich3D",
    "48 8B C4 89 50 10 55 57 41 56 41 57 48 8D 68 A1", 0x0D4030};
inline constexpr Pattern SectorWhich2D{"SectorWhich2D",
    "40 55 53 57 41 56 41 57 48 8B EC 48 81 EC 80 00 00 00", 0x0D42F0};
inline constexpr Pattern SectorPointInside{"SectorPointInside",
    "48 89 5C 24 10 55 56 57 48 83 EC 10 4C 63 59 28", 0x0D73C0};
inline constexpr Pattern FileResolve{"FileResolve",
    "40 56 41 57 48 83 EC 48 49 8B F0 4C 8B F9", 0x090410};
inline constexpr Pattern WaxLoad{"WaxLoad",
    "48 89 4C 24 08 55 53 56 57 41 54 41 55 41 56 41 57 48 8D AC 24 98 FE FF FF", 0x0F0CE0};
inline constexpr Pattern FrameLoad{"FrameLoad",
    "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 48 89 4C 24 08 57 41 56 41 57 48 83 EC 20 48 8D 0D ?? ?? ?? ??", 0x0F1420};
inline constexpr Pattern SectorSendMessage{"SectorSendMessage",
    "48 89 6C 24 18 56 57 41 56 48 83 EC 20 41 8B F9", 0x0D4CC0};
inline constexpr Pattern WallSendMessage{"WallSendMessage",
    "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 48 83 EC 20 48 8B D9 41 8B F9", 0x0EF3D0};
inline constexpr Pattern ElevatorTask{"ElevatorTask",
    "48 8B C4 48 83 EC 58 8B 0D ?? ?? ?? ?? 83 F9 FF 0F 84 ?? ?? ?? ?? 48 89 58 08 48 89 68 10 48 89 70 18 48 8D 35 ?? ?? ?? ??", 0x079310};
inline constexpr Pattern ElevatorHandleMessage{"ElevatorHandleMessage",
    "48 89 5C 24 10 56 48 83 EC 20 48 8B 0D ?? ?? ?? ??", 0x0778D0};
inline constexpr Pattern ElevatorCreate{"ElevatorCreate",
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 48 8B 1D ?? ?? ?? ?? 48 8B F9 8B F2", 0x078930};
inline constexpr Pattern ElevatorAddStop{"ElevatorAddStop",
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 20 48 8B 79 28 8B EA", 0x078DA0};
inline constexpr Pattern ElevatorGotoStop{"ElevatorGotoStop",
    "40 56 48 83 EC 20 4C 8B 49 28 48 8B F1 4D 85 C9", 0x078E80};
inline constexpr Pattern ElevatorStartMoving{"ElevatorStartMoving",
    "40 53 48 83 EC 20 F6 41 78 01 48 8B D9 0F 85 ?? ?? ?? ??", 0x0791B0};
inline constexpr Pattern ElevatorUpdatePosition{"ElevatorUpdatePosition",
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 20 4C 8B 59 48", 0x077780};
inline constexpr Pattern TriggerCreate{"TriggerCreate",
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 56 48 83 EC 20 45 33 F6 8B E9", 0x0E0800};
inline constexpr Pattern TriggerTask{"TriggerTask",
    "48 83 EC 28 B9 FF FF FF FF E8 ?? ?? ?? ??", 0x0E0C30};
inline constexpr Pattern ItemTask{"ItemTask",
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 54 41 56 41 57 48 83 EC 20 33 ED 4C 8D 3D ?? ?? ?? ??", 0x091D80};
inline constexpr Pattern ItemCreateLogic{"ItemCreateLogic",
    "48 89 5C 24 08 48 89 74 24 10 48 89 7C 24 18 41 56 48 83 EC 30 48 8B F9", 0x092690};
inline constexpr Pattern ItemSpawn{"ItemSpawn",
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 20 48 63 F1", 0x092E60};
inline constexpr Pattern SectorCollectItems{"SectorCollectItems",
    "48 83 EC 28 8B 41 3C 39 41 38 75 07 32 C0", 0x0D5050};
inline constexpr Pattern ActorTask{"ActorTask",
    "48 8B C4 48 83 EC 58 83 3D ?? ?? ?? ?? FF", 0x075730};
inline constexpr Pattern ActorHandleMessage{"ActorHandleMessage",
    "40 53 48 83 EC 30 48 8B D9 48 85 C9 75 19", 0x076350};
inline constexpr Pattern ActorCreate{"ActorCreate",
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 30 48 8B 1D ?? ?? ?? ??", 0x075F20};
inline constexpr Pattern ActorIsPlayerVisible{"ActorIsPlayerVisible",
    "48 89 6C 24 10 48 89 74 24 18 57 41 56 41 57 48 83 EC 20 48 8B 2D ?? ?? ?? ??", 0x07B8A0};
inline constexpr Pattern ActorLineOfSight{"ActorLineOfSight",
    "8B 42 18 4C 8B D2 2B 41 18 4C 8B D9 99 44 8B C8", 0x07B7C0};
inline constexpr Pattern ActorDamageFunc{"ActorDamageFunc",
    "40 53 55 56 57 41 54 48 81 EC 90 00 00 00", 0x0D8570};
inline constexpr Pattern ActorAttackFunc{"ActorAttackFunc",
    "48 89 6C 24 18 48 89 74 24 20 41 55 48 83 EC 30", 0x0D7AD0};
inline constexpr Pattern ActorAttackFunc2{"ActorAttackFunc2",
    "40 53 55 41 56 41 57 48 83 EC 28 4C 8B 71 28", 0x0D81A0};
inline constexpr Pattern GeneratorTask{"GeneratorTask",
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 54 41 55 41 56 41 57 48 83 EC 20 8B 1D ?? ?? ?? ??", 0x07C3D0};
inline constexpr Pattern WeaponTask{"WeaponTask",
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 40 33 F6", 0x0F3AF0};
inline constexpr Pattern ProjectileCreate{"ProjectileCreate",
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 48 89 7C 24 20 41 54 41 56 41 57 48 83 EC 30 48 8B 1D ?? ?? ?? ??", 0x0CBAE0};
inline constexpr Pattern ProjectileSetDirection{"ProjectileSetDirection",
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 48 83 EC 30 48 8B 41 18", 0x0CE1C0};
inline constexpr Pattern ProjectileMove{"ProjectileMove",
    "48 89 5C 24 08 48 89 6C 24 10 48 89 74 24 18 57 41 56 41 57 48 83 EC 60 48 8B 71 18", 0x0CD140};
inline constexpr Pattern ProjectileHandleHit{"ProjectileHandleHit",
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 30 48 8B 79 18", 0x0CE7E0};
inline constexpr Pattern ProjectileTask{"ProjectileTask",
    "48 89 5C 24 18 55 56 57 41 54 41 55 41 56 41 57 48 83 EC 60 0F 29 74 24 50", 0x0CE970};
inline constexpr Pattern EffectSpawn{"EffectSpawn",
    "83 F9 FF 0F 84 ?? ?? ?? ?? 48 89 6C 24 10", 0x07D890};
inline constexpr Pattern HudMessage{"HudMessage",
    "89 4C 24 08 53 48 83 EC 50 48 8B 1D ?? ?? ?? ??", 0x0919E0};
inline constexpr Pattern AutomapDrawPlayer{"AutomapDrawPlayer",
    "48 89 6C 24 18 56 48 83 EC 30 48 8B 0D ?? ?? ?? ?? 48 8B 51 78 8B 71 18", 0x0A6030};
inline constexpr Pattern AutomapDrawLine{"AutomapDrawLine",
    "40 55 48 8D 6C 24 B1 48 81 EC 00 01 00 00 80 3D ?? ?? ?? ?? 00 74 33", 0x0A5A60};
inline constexpr Pattern AutomapDrawCircle{"AutomapDrawCircle",
    "40 53 48 83 EC 40 2B 0D ?? ?? ?? ?? 4C 63 1D ?? ?? ?? ?? F3 0F 10 05", 0x0A5540};
inline constexpr Pattern AutomapDrawDot{"AutomapDrawDot",
    "40 53 48 83 EC 60 2B 0D ?? ?? ?? ?? F3 0F 10 05 ?? ?? ?? ?? F3 0F 59 05", 0x0A5E50};
inline constexpr Pattern SoundPlay{"SoundPlay",
    "48 89 5C 24 10 48 89 6C 24 20 56 57 41 56 48 83 EC 30 48 63 F9", 0x0DC5E0};
inline constexpr Pattern SoundPlayAt{"SoundPlayAt",
    "48 89 5C 24 10 48 89 6C 24 18 48 89 74 24 20 57 41 56 41 57 48 83 EC 40 33 DB", 0x0DCC50};
inline constexpr Pattern SoundLoad{"SoundLoad",
    "48 89 5C 24 20 48 89 4C 24 08 55 57 41 57", 0x0DB270};
inline constexpr Pattern AudioPauseAll{"AudioPauseAll",
    "40 53 48 83 EC 20 B1 01 E8 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ?? 33 DB", 0x0DCF80};
inline constexpr Pattern AudioResumeAll{"AudioResumeAll",
    "48 89 5C 24 08 57 48 83 EC 20 33 C9 E8 ?? ?? ?? ?? 48 8B 0D ?? ?? ?? ??", 0x0DD030};
inline constexpr Pattern PlayerReadInput{"PlayerReadInput",
    "40 56 48 83 EC 20 33 F6 B8 00 08 00 00 66 21 05 ?? ?? ?? ?? 48 39 35 ?? ?? ?? ??", 0x0C3590};
inline constexpr Pattern ConsoleArgc{"ConsoleArgc",
    "48 89 5C 24 08 57 48 83 EC 20 48 8B 3D ?? ?? ?? ??", 0x12F250};
inline constexpr Pattern ConsoleArgv{"ConsoleArgv",
    "48 89 5C 24 08 48 89 74 24 10 57 48 83 EC 30 48 63 DA", 0x12F2D0};
inline constexpr Pattern ConsoleCmdWarp{"ConsoleCmdWarp",
    "48 83 EC 38 E8 ?? ?? ?? ?? 83 F8 03 7D 10", 0x0A4730};
} // namespace pat

// ---- globals ----------------------------------------------------------------
namespace data {
// std::uint8_t
inline constexpr DataPattern g_paused{"g_paused",
    "0F B6 05 ?? ?? ?? ?? 0F 44 C1",
    0x54C8D6, 3, 7, 0x1779A3};
// std::int32_t - 1 = mission running
inline constexpr DataPattern g_gameMode{"g_gameMode",
    "44 89 3D ?? ?? ?? ?? 48 85 C9",
    0x487A98, 3, 7, 0x0A0F20};
// std::uint32_t - 144 per second
inline constexpr DataPattern g_curTick{"g_curTick",
    "44 8B 35 ?? ?? ?? ?? 41 8B EF",
    0x55EAB4, 3, 7, 0x068C12};
// std::int32_t - 16.16 seconds
inline constexpr DataPattern g_deltaTime{"g_deltaTime",
    "48 63 05 ?? ?? ?? ?? 48 8B CA",
    0x55F09C, 3, 7, 0x077815};
// std::int32_t - 1 while game thread runs a frame
inline constexpr DataPattern g_frameSync{"g_frameSync",
    "8B 05 ?? ?? ?? ?? 90 85 C0 75 14",
    0x66EB8C, 2, 6, 0x0A1B5E};
// std::int32_t
inline constexpr DataPattern g_currentTaskId{"g_currentTaskId",
    "89 05 ?? ?? ?? ?? 48 8B 41 38",
    0x648A5C, 2, 6, 0x0DF356};
// std::int32_t
inline constexpr DataPattern g_msg{"g_msg",
    "89 2D ?? ?? ?? ?? EB 07 8B D6",
    0x648A68, 2, 6, 0x0750E7};
// std::int32_t
inline constexpr DataPattern g_msgArg1{"g_msgArg1",
    "44 8B 05 ?? ?? ?? ?? 48 85 C9",
    0x648A6C, 3, 7, 0x0778F5};
// std::int32_t
inline constexpr DataPattern g_msgArg2{"g_msgArg2",
    "89 05 ?? ?? ?? ?? 48 8B 4F 08",
    0x648A70, 2, 6, 0x07957C};
// std::uint32_t
inline constexpr DataPattern g_msgEvent{"g_msgEvent",
    "89 3D ?? ?? ?? ?? 48 8B 86 A0 00 00 00",
    0x648A84, 2, 6, 0x0D4D5C};
// void*
inline constexpr DataPattern g_msgTarget{"g_msgTarget",
    "48 8B 1D ?? ?? ?? ?? 41 2B CE",
    0x648A88, 3, 7, 0x091DC2};
// SecObject*
inline constexpr DataPattern g_msgEntity{"g_msgEntity",
    "4C 89 2D ?? ?? ?? ?? 8B 57 10",
    0x648A90, 3, 7, 0x079622};
// char - char[0x40]
inline constexpr DataPattern g_levelName{"g_levelName",
    "48 8D 1D ?? ?? ?? ?? 48 8B CB FF 15 ?? ?? ?? ??",
    0x55F0A0, 3, 7, 0x099C3B};
// std::int32_t - 1-based
inline constexpr DataPattern g_levelIndex{"g_levelIndex",
    "44 8B 2D ?? ?? ?? ?? 45 32 E4",
    0x707918, 3, 7, 0x072BCA};
// std::int32_t
inline constexpr DataPattern g_levelCount{"g_levelCount",
    "89 05 ?? ?? ?? ?? 85 C0 74 4A",
    0x70791C, 2, 6, 0x07F944};
// char**
inline constexpr DataPattern g_levelNames{"g_levelNames",
    "48 8B 05 ?? ?? ?? ?? 4C 89 10",
    0x707928, 3, 7, 0x08096F};
// std::int32_t
inline constexpr DataPattern g_agentIndex{"g_agentIndex",
    "48 63 3D ?? ?? ?? ?? 83 FB 0E",
    0x55E6C4, 3, 7, 0x0A322F};
// AgentRecord - array
inline constexpr DataPattern g_agentRecords{"g_agentRecords",
    "48 8D 3D ?? ?? ?? ?? 8D 6E 09",
    0x487AA0, 3, 7, 0x06BB69};
// std::uint8_t
inline constexpr DataPattern g_endMission{"g_endMission",
    "C6 05 ?? ?? ?? ?? 01 90 F0 09 1C 24",
    0x7002E9, 2, 7, 0x11BD2F};
// std::uint8_t
inline constexpr DataPattern g_missionCompleted{"g_missionCompleted",
    "0F B6 15 ?? ?? ?? ?? 48 8D 4D B0",
    0x55F187, 3, 7, 0x16EC7E};
// std::uint8_t
inline constexpr DataPattern g_abortToMenu{"g_abortToMenu",
    "C6 05 ?? ?? ?? ?? 01 48 83 C4 58 C3",
    0x7002E8, 2, 7, 0x09EF2B};
// std::uint8_t - u8[20]: 0-9 TRIG, 10-19 ITEM
inline constexpr DataPattern g_goals{"g_goals",
    "4C 8D 35 ?? ?? ?? ?? 42 C6 04 36 01",
    0x55F030, 3, 7, 0x099A02};
// std::int32_t
inline constexpr DataPattern g_sectorCount{"g_sectorCount",
    "8B 0D ?? ?? ?? ?? 85 C9 7E 37",
    0x55F0E0, 2, 6, 0x0A697A};
// RSector* - array base
inline constexpr DataPattern g_sectors{"g_sectors",
    "48 8B 05 ?? ?? ?? ?? 48 03 E8",
    0x55F0E8, 3, 7, 0x07C852};
// RSector*
inline constexpr DataPattern g_completeSector{"g_completeSector",
    "4C 89 3D ?? ?? ?? ?? EB 49 48 8D 15 ?? ?? ?? ??",
    0x55EC50, 3, 7, 0x09A5F8};
// RSector*
inline constexpr DataPattern g_bossSector{"g_bossSector",
    "4C 89 3D ?? ?? ?? ?? EB 28 48 8D 15 ?? ?? ?? ??",
    0x55EC68, 3, 7, 0x09A619};
// RSector*
inline constexpr DataPattern g_mohcSector{"g_mohcSector",
    "48 8B 0D ?? ?? ?? ?? 85 C0 49 0F 44 CF",
    0x55EC70, 3, 7, 0x09A636};
// SecObject*
inline constexpr DataPattern g_playerObject{"g_playerObject",
    "48 8B 15 ?? ?? ?? ?? 49 63 C0",
    0x5682A0, 3, 7, 0x069325};
// Logic - SecObject* at +0x18
inline constexpr DataPattern g_playerLogic{"g_playerLogic",
    "48 8D 15 ?? ?? ?? ?? 48 89 0D ?? ?? ?? ??",
    0x568250, 3, 7, 0x0BFDF5};
// SecObject*
inline constexpr DataPattern g_eyeObject{"g_eyeObject",
    "48 8B 0D ?? ?? ?? ?? 48 3B CB",
    0x55E9D0, 3, 7, 0x07430F};
// std::int32_t - AI aims here
inline constexpr DataPattern g_eyePosX{"g_eyePosX",
    "2B 05 ?? ?? ?? ?? 44 8B 4B 20",
    0x55E9A0, 2, 6, 0x0CED23};
// std::int32_t
inline constexpr DataPattern g_eyePosY{"g_eyePosY",
    "44 8B 05 ?? ?? ?? ?? 41 2B C0",
    0x55E9A4, 3, 7, 0x0CED08};
// std::int32_t
inline constexpr DataPattern g_eyePosZ{"g_eyePosZ",
    "2B 05 ?? ?? ?? ?? 33 FA 2B FA",
    0x55E9A8, 2, 6, 0x0CED33};
// PlayerInfo - overlay, see df_types.h
inline constexpr DataPattern g_playerInfo{"g_playerInfo",
    "0F B6 05 ?? ?? ?? ?? 88 42 17",
    0x5681C0, 3, 7, 0x0C01E0};
// std::int32_t
inline constexpr DataPattern g_health{"g_health",
    "8B 3D ?? ?? ?? ?? 45 0F B6 F8",
    0x568200, 2, 6, 0x0C312E};
// std::int32_t - max 200
inline constexpr DataPattern g_shields{"g_shields",
    "81 3D ?? ?? ?? ?? C8 00 00 00",
    0x568204, 2, 10, 0x092145};
// std::int32_t - 16.16, max 0x20000
inline constexpr DataPattern g_battery{"g_battery",
    "6B 05 ?? ?? ?? ?? 64 99 2B C2",
    0x568208, 2, 7, 0x08FA6D};
// std::int32_t - max 9
inline constexpr DataPattern g_lives{"g_lives",
    "0F B6 05 ?? ?? ?? ?? 88 44 35 A6",
    0x487E6C, 3, 7, 0x0A3419};
// std::uint8_t
inline constexpr DataPattern g_playerDead{"g_playerDead",
    "40 38 2D ?? ?? ?? ?? 41 0F B6 D6",
    0x56824F, 3, 7, 0x091DD7};
// std::uint32_t
inline constexpr DataPattern g_deathTick{"g_deathTick",
    "3B 05 ?? ?? ?? ?? 72 13 80 4E 7C 02",
    0x568248, 2, 6, 0x0D7C22};
// std::uint32_t
inline constexpr DataPattern g_invulnUntilTick{"g_invulnUntilTick",
    "3B 05 ?? ?? ?? ?? 0F 86 ?? ?? ?? ?? 44 38 25 ?? ?? ?? ??",
    0x7083F4, 2, 6, 0x0C3199};
// SafeSpot*
inline constexpr DataPattern g_safeSpot{"g_safeSpot",
    "48 89 0D ?? ?? ?? ?? 48 8B 4B 78",
    0x705E08, 3, 7, 0x0C1BA9};
// std::int16_t - angle14, authoritative
inline constexpr DataPattern g_playerYaw{"g_playerYaw",
    "66 89 05 ?? ?? ?? ?? 8B 41 1C",
    0x5681FC, 3, 7, 0x0BFE53};
// std::int32_t - +-0x7ff
inline constexpr DataPattern g_playerPitch{"g_playerPitch",
    "44 8B 0D ?? ?? ?? ?? 41 F7 E8",
    0x70289C, 3, 7, 0x0C299D};
// std::int32_t
inline constexpr DataPattern g_playerRoll{"g_playerRoll",
    "89 35 ?? ?? ?? ?? 48 8B 14 D8",
    0x702958, 2, 6, 0x0BFE9C};
// std::int32_t - write together with obj->pos.y
inline constexpr DataPattern g_playerYPos{"g_playerYPos",
    "89 15 ?? ?? ?? ?? 3B C8 7D 0B",
    0x5681BC, 2, 6, 0x0C292F};
// std::int32_t
inline constexpr DataPattern g_playerMoveX{"g_playerMoveX",
    "0B 15 ?? ?? ?? ?? 48 8B 4B 78",
    0x568290, 2, 6, 0x0C17C9};
// std::int32_t
inline constexpr DataPattern g_playerMoveZ{"g_playerMoveZ",
    "44 8B 05 ?? ?? ?? ?? 44 03 C2",
    0x568298, 3, 7, 0x0C079C};
// std::int32_t
inline constexpr DataPattern g_playerVelX{"g_playerVelX",
    "01 0D ?? ?? ?? ?? 48 C1 F8 10",
    0x568244, 2, 6, 0x0C0C44};
// std::int32_t
inline constexpr DataPattern g_playerVelY{"g_playerVelY",
    "89 0D ?? ?? ?? ?? 41 0F 4C C1",
    0x568234, 2, 6, 0x0C204B};
// std::int32_t
inline constexpr DataPattern g_playerVelZ{"g_playerVelZ",
    "44 89 15 ?? ?? ?? ?? 41 8B F2",
    0x56823C, 3, 7, 0x0C139B};
// std::uint32_t - see InputBit
inline constexpr DataPattern g_inputBits{"g_inputBits",
    "8B 05 ?? ?? ?? ?? C1 E8 0A A8 01",
    0x708400, 2, 6, 0x0C0DB9};
// std::int32_t - see WeaponId
inline constexpr DataPattern g_curWeapon{"g_curWeapon",
    "44 8B 1D ?? ?? ?? ?? 41 8B CB",
    0x487ECC, 3, 7, 0x0BFED8};
// std::uint8_t
inline constexpr DataPattern g_ownPistol{"g_ownPistol",
    "0F B6 0D ?? ?? ?? ?? 48 8B D0",
    0x487DEF, 3, 7, 0x0C00F1};
// std::uint8_t
inline constexpr DataPattern g_ownThermal{"g_ownThermal",
    "0F B6 05 ?? ?? ?? ?? 88 44 35 89",
    0x487DEE, 3, 7, 0x0A32DA};
// std::uint8_t
inline constexpr DataPattern g_ownMine{"g_ownMine",
    "0F B6 05 ?? ?? ?? ?? 88 44 35 8D",
    0x487DF6, 3, 7, 0x0A3306};
// char - path buffer used by loaders
inline constexpr DataPattern g_filePath{"g_filePath",
    "48 8D 15 ?? ?? ?? ?? 49 8B F0",
    0x55E410, 3, 7, 0x06AB8C};
// Allocator* - elements are InfElevator
inline constexpr DataPattern g_elevators{"g_elevators",
    "48 8B 1D ?? ?? ?? ?? 48 8B F9 8B F2",
    0x67AAE8, 3, 7, 0x07893F};
// Allocator*
inline constexpr DataPattern g_teleports{"g_teleports",
    "48 8B 3D ?? ?? ?? ?? 48 8B EA",
    0x648AA0, 3, 7, 0x0DFCEA};
// Allocator* - elements are ActorDispatch
inline constexpr DataPattern g_actors{"g_actors",
    "48 8B 15 ?? ?? ?? ?? 48 85 D2 74 54",
    0x67A718, 3, 7, 0x0756B6};
// ActorDispatch*
inline constexpr DataPattern g_currentActor{"g_currentActor",
    "48 89 1D ?? ?? ?? ?? 48 85 FF",
    0x55E1C0, 3, 7, 0x07601D};
// ItemAsset - array indexed by ItemId
inline constexpr DataPattern g_itemAssets{"g_itemAssets",
    "48 8D 2D ?? ?? ?? ?? 48 8B FE",
    0x707CB0, 3, 7, 0x092E84};
// char - char[0x50]
inline constexpr DataPattern g_hudText{"g_hudText",
    "48 8D 0D ?? ?? ?? ?? 48 8B 7C 24 70",
    0x707C20, 3, 7, 0x091B21};
// std::uint32_t
inline constexpr DataPattern g_hudTextExpireTick{"g_hudTextExpireTick",
    "89 05 ?? ?? ?? ?? 8B 44 24 60",
    0x707C74, 2, 6, 0x091B68};
// std::int32_t
inline constexpr DataPattern g_hudTextPriority{"g_hudTextPriority",
    "44 89 25 ?? ?? ?? ?? 89 05 ?? ?? ?? ??",
    0x707C70, 3, 7, 0x0A1543};
// std::int32_t
inline constexpr DataPattern g_hudTextDirty{"g_hudTextDirty",
    "89 05 ?? ?? ?? ?? 48 8B 74 24 68",
    0x48981C, 2, 6, 0x091B7B};
// std::uint8_t - disables achievements
inline constexpr DataPattern g_modLoaded{"g_modLoaded",
    "80 3D ?? ?? ?? ?? 00 C6 07 01",
    0x55F119, 2, 7, 0x067845};
// std::int32_t
inline constexpr DataPattern g_weaponTaskId{"g_weaponTaskId",
    "89 3D ?? ?? ?? ?? 85 C9 74 0B",
    0x648DBC, 2, 6, 0x09FD26};
// std::int32_t
inline constexpr DataPattern g_itemTaskId{"g_itemTaskId",
    "44 8B 0D ?? ?? ?? ?? 48 8B D8",
    0x6FF8E8, 3, 7, 0x0926B8};
// std::int32_t
inline constexpr DataPattern g_elevatorTaskId{"g_elevatorTaskId",
    "8B 0D ?? ?? ?? ?? 48 89 70 08",
    0x55E1C8, 2, 6, 0x078C9A};
// std::int32_t
inline constexpr DataPattern g_triggerTaskId{"g_triggerTaskId",
    "8B 0D ?? ?? ?? ?? 48 83 C4 20",
    0x708D70, 2, 6, 0x0E0B96};
// std::int32_t
inline constexpr DataPattern g_actorTaskId{"g_actorTaskId",
    "44 8B 0D ?? ?? ?? ?? B8 55 25 00 00",
    0x67A65C, 3, 7, 0x075F90};
// std::int32_t
inline constexpr DataPattern g_projectileTaskId{"g_projectileTaskId",
    "89 1D ?? ?? ?? ?? 4C 8B 04 F9 41 C7 40 60 1B 02 00 00",
    0x708944, 2, 6, 0x09F387};
// TAB automap globals (Automap_Render 0xA1620, Automap_Draw 0xA68D0, Automap_Control 0xA7170)
// std::uint8_t - non-zero when TAB overlay automap is open
inline constexpr DataPattern g_automapActive{"g_automapActive",
    "80 3D ?? ?? ?? ?? 00 0F 84 ?? ?? ?? ?? 83 3D ?? ?? ?? ?? 01 C6 05 ?? ?? ?? ?? 00",
    0x55F09A, 2, 7, 0x0A1773};
// std::int32_t - 1 = Remaster HD, 0 = Classic 320x200
inline constexpr DataPattern g_remasterMode{"g_remasterMode",
    "80 3D ?? ?? ?? ?? 00 0F 84 ?? ?? ?? ?? 83 3D ?? ?? ?? ?? 01 C6 05 ?? ?? ?? ?? 00",
    0x56837C, 15, 20, 0x0A1773};
// std::uint8_t - non-zero when PDA view is rendering its own map
inline constexpr DataPattern g_pdaActive{"g_pdaActive",
    "80 3D ?? ?? ?? ?? 00 0F 84 ?? ?? ?? ?? 83 3D ?? ?? ?? ?? 01 C6 05 ?? ?? ?? ?? 00",
    0x7002EB, 22, 27, 0x0A1773};
// std::int32_t - automap viewport center X in pixels (width/2 in HD, 159 in Classic)
inline constexpr DataPattern g_mapScreenCx{"g_mapScreenCx",
    "C7 05 ?? ?? ?? ?? 9F 00 00 00 C7 05 ?? ?? ?? ?? 63 00 00 00 C7 05 ?? ?? ?? ?? 00 00 80 3F C7 05 ?? ?? ?? ?? 00 00 80 3F 0F 85",
    0x7014FC, 2, 10, 0x0A179C};
// std::int32_t - automap viewport center Y in pixels (height/2 in HD, 99 in Classic)
inline constexpr DataPattern g_mapScreenCy{"g_mapScreenCy",
    "C7 05 ?? ?? ?? ?? 9F 00 00 00 C7 05 ?? ?? ?? ?? 63 00 00 00 C7 05 ?? ?? ?? ?? 00 00 80 3F C7 05 ?? ?? ?? ?? 00 00 80 3F 0F 85",
    0x7015B8, 12, 20, 0x0A179C};
// float - automap horizontal scale (width/320.0f in HD, 1.0f in Classic)
inline constexpr DataPattern g_mapScaleX{"g_mapScaleX",
    "C7 05 ?? ?? ?? ?? 9F 00 00 00 C7 05 ?? ?? ?? ?? 63 00 00 00 C7 05 ?? ?? ?? ?? 00 00 80 3F C7 05 ?? ?? ?? ?? 00 00 80 3F 0F 85",
    0x7015BC, 22, 30, 0x0A179C};
// float - automap vertical scale (height/200.0f in HD, 1.0f in Classic)
inline constexpr DataPattern g_mapScaleY{"g_mapScaleY",
    "C7 05 ?? ?? ?? ?? 9F 00 00 00 C7 05 ?? ?? ?? ?? 63 00 00 00 C7 05 ?? ?? ?? ?? 00 00 80 3F C7 05 ?? ?? ?? ?? 00 00 80 3F 0F 85",
    0x701738, 32, 40, 0x0A179C};
// fixed16_16 - automap center world X
inline constexpr DataPattern g_mapX0{"g_mapX0",
    "80 3D ?? ?? ?? ?? 00 74 0F 44 8B 05 ?? ?? ?? ?? 8B 0D ?? ?? ?? ?? EB 0D 44 8B 05",
    0x70126C, 12, 16, 0x0A1939};
// fixed16_16 - automap center world Z
inline constexpr DataPattern g_mapZ0{"g_mapZ0",
    "80 3D ?? ?? ?? ?? 00 74 0F 44 8B 05 ?? ?? ?? ?? 8B 0D ?? ?? ?? ?? EB 0D 44 8B 05",
    0x701378, 18, 22, 0x0A1939};
// std::int32_t - non-zero when showing all floor layers at once
inline constexpr DataPattern g_mapAllLayers{"g_mapAllLayers",
    "83 3D ?? ?? ?? ?? 00 75 0E 8B 05 ?? ?? ?? ?? 39 83 BC 00 00 00 75 0E",
    0x701268, 2, 7, 0x0A6989};
// std::int32_t - currently displayed floor layer
inline constexpr DataPattern g_mapLayer{"g_mapLayer",
    "83 3D ?? ?? ?? ?? 00 75 0E 8B 05 ?? ?? ?? ?? 39 83 BC 00 00 00 75 0E",
    0x700EA8, 11, 15, 0x0A6989};
// fixed16_16 - automap zoom scale
inline constexpr DataPattern g_mapZoom{"g_mapZoom",
    "B8 00 00 20 00 3B D0 0F 4F D0 89 15 ?? ?? ?? ?? 48 83 C4 28 E9",
    0x489CA4, 12, 16, 0x0A7338};
// std::uint8_t[256*3] - RGB palette read by AutomapDrawLine/Circle/Dot
inline constexpr DataPattern g_automapPalette{"g_automapPalette",
    "4C 8D 05 ?? ?? ?? ?? F3 0F 59 25 ?? ?? ?? ?? 0F 28 D6 C6 45",
    0x708D90, 3, 7, 0x0A5BF5};
// std::uint8_t - non-zero freezes local player movement/input inside PlayerReadInput (0x0C3590)
inline constexpr DataPattern g_playerFrozen{"g_playerFrozen",
    "40 38 35 ?? ?? ?? ?? 0F 85 FD 06 00 00",
    0x48A628, 3, 7, 0x0C35F6};
// std::uint32_t - number of active native confirmation/prompt dialogs on the menu stack
inline constexpr DataPattern g_promptCount{"g_promptCount",
    "8B 05 ?? ?? ?? ?? 85 C0 75 1F 41 B8 D8 01",
    0x4A36FC, 2, 6, 0x178C02};
} // namespace data

} // namespace df::sdk
