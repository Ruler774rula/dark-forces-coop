// Engine struct layouts for Star Wars: Dark Forces Remaster (x64).
// Every named field was read from decompiled code (evidence in docs/engine-map.md).
// `_xNN` members are padding or unidentified data: do not assume their meaning.
// Static analysis only; nothing here has been checked in a running game.
#pragma once

#include <cstddef>
#include <cstdint>

namespace df::sdk {

using fixed16_16 = std::int32_t; // 65536 = 1.0
using angle14_t = std::int16_t;  // 16384 = 360 degrees
using tick_t = std::uint32_t;    // 144 per second

inline constexpr fixed16_16 kFixedOne = 0x10000;
inline constexpr std::int32_t kAngleFull = 0x4000;
inline constexpr tick_t kTicksPerSecond = 144;

constexpr float fixedToFloat(fixed16_16 v) { return static_cast<float>(v) / 65536.0f; }
constexpr fixed16_16 floatToFixed(float v) { return static_cast<fixed16_16>(v * 65536.0f); }

struct SecObject;
struct RSector;
struct RWall;
struct Logic;

// The Y axis points DOWN: ceilingHeight <= y <= floorHeight.
struct Vec3Fx { fixed16_16 x, y, z; };
struct Vec2Fx { fixed16_16 x, z; };

// ---- containers ----------------------------------------------------------
// Doubly linked list; the element payload starts 0x10 bytes into each node.
struct AllocNode {
    AllocNode* prev;
    AllocNode* next;
    void* payload() { return this + 1; }
};

struct Allocator {
    AllocNode* head;
    AllocNode* tail;
    AllocNode* iter;     // shared iteration cursor: do not disturb mid-engine-loop
    AllocNode* iterPrev;
    std::uint64_t elemSize;
    std::int32_t refCount;
    std::int32_t _x2C;
    std::uint64_t _x30;
};

// ---- WAX sprites (offsets are relative to the Wax base, 0 = none) -----------
struct Wax {
    std::uint8_t _x00[0x10];
    fixed16_16 xScale;             // 0x10
    fixed16_16 yScale;             // 0x14
    std::uint8_t _x18[8];
    std::uint32_t animOffsets[32]; // 0x20
};

struct WaxAnim {
    fixed16_16 worldWidth;         // 0x00
    fixed16_16 worldHeight;        // 0x04
    std::int32_t frameRate;        // 0x08
    std::int32_t frameCount;       // 0x0C
    std::uint8_t _x10[0xC];
    std::uint32_t viewOffsets[32]; // 0x1C
};

struct WaxView {
    std::uint8_t _x00[0x10];
    std::uint32_t frameOffsets[32]; // 0x10
};

struct WaxFrame {
    std::uint8_t _x00[8];
    std::int32_t flip;          // 0x08
    std::uint32_t cellOffset;   // 0x0C
    std::int32_t widthWS;       // 0x10
    std::int32_t heightWS;      // 0x14
};

struct WaxCell {
    std::int32_t sizeX;         // 0x00
    std::int32_t sizeY;         // 0x04
    std::int32_t compressed;    // 0x08
    std::uint8_t _x0C[4];
    std::uint32_t columnOffset; // 0x10
    std::uint8_t _x14[2];
    std::uint16_t textureId;    // 0x16
};

// ---- objects -------------------------------------------------------------
enum class ObjType : std::uint32_t { Spirit = 0, Sprite = 1, Model3D = 2, Frame = 3 };

namespace EntityFlag {
inline constexpr std::uint32_t kFaction = 0x1;
inline constexpr std::uint32_t kProjectile = 0x8;
inline constexpr std::uint32_t kItem = 0x80;
inline constexpr std::uint32_t kCorpse = 0x200;
inline constexpr std::uint32_t kGenerator = 0x400;
inline constexpr std::uint32_t kPlayer = 0x80000000u;
} // namespace EntityFlag

struct SecObject {
    SecObject* self;             // 0x00
    ObjType type;                // 0x08
    std::uint32_t entityFlags;   // 0x0C
    void* projectileLogic;       // 0x10
    Vec3Fx pos;                  // 0x18
    std::uint8_t _x24[0x18];
    fixed16_16 worldWidth;       // 0x3C  collision radius; -1 until sprite set
    fixed16_16 worldHeight;      // 0x40
    fixed16_16 transform[9];     // 0x44  3DO rotation matrix
    void* asset;                 // 0x68  Wax* / 3DO / frame
    std::int32_t frame;          // 0x70
    std::int32_t anim;           // 0x74
    RSector* sector;             // 0x78
    Allocator* logics;           // 0x80  elements are Logic*
    std::uint32_t flags;         // 0x88  initialised to 0x14
    angle14_t pitch;             // 0x8C
    angle14_t yaw;               // 0x8E
    angle14_t roll;              // 0x90
    std::uint16_t sectorIndex;   // 0x92  slot in sector->objectList
    std::uint32_t _x94;
};

// ---- level geometry ------------------------------------------------------
struct RWall {
    std::int32_t id;             // 0x00
    std::int32_t index;          // 0x04
    std::uint8_t _x08[8];
    RSector* sector;             // 0x10
    RSector* nextSector;         // 0x18
    RWall* mirrorWall;           // 0x20
    std::int32_t _x28;           // 0x28
    std::int32_t mirrorIndex;    // 0x2C
    Vec2Fx* w0;                  // 0x30
    Vec2Fx* w1;                  // 0x38
    Vec2Fx* v0;                  // 0x40
    Vec2Fx* v1;                  // 0x48
    void* topTex;                // 0x50
    void* midTex;                // 0x58
    void* botTex;                // 0x60
    void* signTex;               // 0x68
    std::uint8_t _x70[0x10];
    Vec2Fx topOffset;            // 0x80
    Vec2Fx midOffset;            // 0x88
    Vec2Fx botOffset;            // 0x90
    Vec2Fx signOffset;           // 0x98
    std::uint8_t _xA0[8];
    fixed16_16 length;           // 0xA8
    std::uint8_t _xAC[0xC];
    Allocator* infLink;          // 0xB8
    std::uint32_t flags1;        // 0xC0
    std::uint32_t flags2;        // 0xC4
    std::uint32_t flags3;        // 0xC8
    Vec2Fx worldPos0;            // 0xCC
    std::int32_t light;          // 0xD4
    angle14_t angle;             // 0xD8
    std::uint8_t _xDA[6];
};

struct RSector {
    RSector* self;               // 0x00
    std::int32_t id;             // 0x08
    std::uint8_t _x0C[8];
    std::int32_t vertexCount;    // 0x14
    Vec2Fx* verticesWS;          // 0x18
    Vec2Fx* verticesVS;          // 0x20
    std::int32_t wallCount;      // 0x28
    std::int32_t _x2C;
    RWall* walls;                // 0x30
    fixed16_16 floorHeight;      // 0x38
    fixed16_16 ceilingHeight;    // 0x3C
    std::uint8_t _x40[0x10];
    fixed16_16 ambient;          // 0x50
    std::int32_t _x54;
    void* floorTex;              // 0x58
    void* ceilingTex;            // 0x60
    std::uint8_t _x68[8];
    Vec2Fx floorOffset;          // 0x70
    Vec2Fx ceilingOffset;        // 0x78
    std::int32_t objectCount;    // 0x80  occupied slots, not array length
    std::int32_t _x84;
    SecObject** objectList;      // 0x88  may contain null holes
    std::int32_t objectCapacity; // 0x90
    std::int32_t searchKey;      // 0x94
    fixed16_16 secondHeight;     // 0x98
    std::int32_t _x9C;
    Allocator* infLink;          // 0xA0
    std::uint8_t _xA8[8];
    std::uint32_t flags1;        // 0xB0
    std::uint32_t flags2;        // 0xB4
    std::uint32_t flags3;        // 0xB8
    std::int32_t layer;          // 0xBC
    fixed16_16 minX;             // 0xC0
    fixed16_16 minZ;             // 0xC4
    fixed16_16 maxX;             // 0xC8
    fixed16_16 maxZ;             // 0xCC
};

// ---- logics --------------------------------------------------------------
enum class LogicType : std::uint32_t {
    Actor = 0, BobaFett = 1, KellDragon = 2, Mousebot = 3, DarkTrooper1 = 4,
    DarkTrooper2 = 5, DarkTrooper3 = 6, Turret = 7, Welder = 8, Animation = 9,
    Generator = 0xB, Player = 0xD, Projectile = 0xE, Item = 0xF, Key = 0x10, Update = 0x12,
};

struct Logic {
    LogicType type;              // 0x00
    std::uint8_t _x04[0x14];
    SecObject* obj;              // 0x18
    void* objListNode;           // 0x20
    std::int32_t taskId;         // 0x28
    std::int32_t _x2C;
    void* cleanup;               // 0x30
};

struct ProjectileLogic {
    Logic logic;                 // 0x00
    std::int32_t projType;       // 0x38
    fixed16_16 damage;           // 0x3C
    std::uint8_t _x40[0x2C];
    fixed16_16 speed;            // 0x6C
    std::uint8_t _x70[0x18];
    SecObject* excludeObj;       // 0x88
    SecObject* source;           // 0x90
    std::uint8_t _x98[8];
    tick_t endTick;              // 0xA0
    std::uint8_t _xA4[0x1C];
    void* updateFunc;            // 0xC0
    std::uint8_t _xC8[8];
    std::uint32_t flags;         // 0xD0
    std::uint32_t _xD4;
};

enum class ItemCategory : std::uint32_t {
    Objective = 1, Weapon = 2, Value = 4, Inventory = 8, Code = 0x10, PowerUp = 0x20, Pile = 0x40,
};

enum class ItemId : std::int32_t {
    Plans, Phrik, Nava, DtWeapon, Datatape, Rifle, Autogun, Mortar, Fusion, Concussion,
    Cannon, Energy, Power, Plasma, Detonator, Detonators, Shell, Shells, Mine, Mines,
    Missile, Missiles, Shield, RedKey, YellowKey, BlueKey, Goggles, Cleats, Mask, Battery,
    Code1, Code2, Code3, Code4, Code5, Code6, Code7, Code8, Code9,
    Invincible, Supercharge, Revive, Life, Medkit, Pile,
};

struct ItemLogic {
    Logic logic;                 // 0x00
    ItemId itemId;               // 0x38
    std::int32_t weaponId;       // 0x3C
    ItemCategory category;       // 0x40
    std::int32_t _x44;
    std::uint8_t* flag;          // 0x48  inventory byte set on pickup
    std::int32_t* value;         // 0x50  ammo/health counter increased on pickup
    std::int32_t amount;         // 0x58
    std::int32_t msgId;          // 0x5C
    std::int32_t msgId2;         // 0x60
    std::int32_t maxValue;       // 0x64
};

struct ItemAsset {
    void* asset;                 // 0x00
    std::uint8_t isWax;          // 0x08
    std::uint8_t _x09[7];
};

// ---- actors (generic enemies) --------------------------------------------
struct ActorModule {
    void* func;                  // 0x00  int(ActorModule*, moveModule*)
    void* msgFunc;               // 0x08
    std::uint8_t _x10[8];
    void* cleanup;               // 0x18
    tick_t nextTick;             // 0x20
    std::uint32_t _x24;
    SecObject* obj;              // 0x28
};

struct DamageModule {
    ActorModule header;          // 0x00
    std::uint8_t _x30[0x90];
    fixed16_16 hitPoints;        // 0xC0
    std::int32_t dropItem;       // 0xC4  -1 = none
    std::int32_t hurtSound;      // 0xC8
    std::uint8_t _xCC[8];
    std::int32_t stopOnHit;      // 0xD4
    std::int32_t deathEffect;    // 0xD8
    std::int32_t _xDC;
};

struct ActorDispatch {
    Logic logic;                 // 0x00
    ActorModule* modules[6];     // 0x38  [damage module is one of these]
    void* moveModule;            // 0x68
    void* animTable;             // 0x70
    std::int32_t delay;          // 0x78
    tick_t nextTick;             // 0x7C
    std::uint8_t _x80[0x10];
    Vec3Fx velocity;             // 0x90
    Vec2Fx lastSeenPlayer;       // 0x9C
    std::uint8_t _xA4[4];
    std::uint32_t flags;         // 0xA8
    std::uint32_t _xAC;
};

// ---- INF -----------------------------------------------------------------
struct InfLink {
    std::int32_t type;           // 0x00
    std::int32_t taskId;         // 0x04
    void* data;                  // 0x08  InfElevator* / Trigger*
    std::uint32_t eventMask;     // 0x10
    std::uint32_t entityMask;    // 0x14
    Allocator* parent;           // 0x18
    void* freeFunc;              // 0x20
};

struct InfStop {
    fixed16_16 value;            // 0x00
    std::int32_t delay;          // 0x04  ticks; -1 hold, -2 terminate, -3 complete mission
    Allocator* messages;         // 0x08  elements are InfStopMessage
    void* adjoinCmds;            // 0x10
    std::int32_t sound;          // 0x18
    std::int32_t _x1C;
    void* floorTex;              // 0x20
    void* ceilingTex;            // 0x28
};

struct InfStopMessage {
    RSector* sector;             // 0x00
    RWall* wall;                 // 0x08
    std::int32_t msg;            // 0x10
    std::uint32_t event;         // 0x14
    std::int32_t arg1;           // 0x18
    std::int32_t arg2;           // 0x1C
};

namespace ElevFlag {
inline constexpr std::uint8_t kMoving = 1;
inline constexpr std::uint8_t kEnabled = 2;
} // namespace ElevFlag

struct InfElevator {
    InfElevator* self;           // 0x00
    std::int32_t type;           // 0x08  0..10, selects the update function
    std::int32_t trigMove;       // 0x0C
    RSector* sector;             // 0x10
    std::int32_t key;            // 0x18  0 or ItemId 0x17..0x19
    std::int32_t _x1C;
    tick_t nextTick;             // 0x20
    std::uint32_t _x24;
    Allocator* stops;            // 0x28  elements are InfStop
    std::uint8_t _x30[8];
    InfStop* nextStop;           // 0x38
    fixed16_16 speed;            // 0x40
    std::int32_t _x44;
    fixed16_16* value;           // 0x48  the quantity being moved
    fixed16_16 iValue;           // 0x50
    Vec2Fx center;               // 0x54
    std::int32_t _x5C;
    std::int32_t sounds[3];      // 0x60
    std::int32_t loopSoundId;    // 0x6C
    std::uint8_t _x70[8];
    std::uint8_t flags;          // 0x78  ElevFlag
    std::uint8_t _x79[7];
};

struct TriggerTarget {           // element of Trigger::targets
    RSector* sector;             // 0x00
    RWall* wall;                 // 0x08
    std::uint32_t eventMask;     // 0x10
    std::uint32_t _x14;
};

struct Trigger {
    std::int32_t type;           // 0x00  1 = on a sector, 0/2/3/4 = on a wall
    std::int32_t _x04;
    InfLink* link;               // 0x08
    void* animTex;               // 0x10
    Allocator* targets;          // 0x18
    std::int32_t msg;            // 0x20  default 7
    std::uint32_t event;         // 0x24
    std::int32_t arg1;           // 0x28
    std::int32_t arg2;           // 0x2C
    std::uint8_t _x30[0x18];
    std::uint8_t enabled;        // 0x48
    std::uint8_t _x49[7];
    void* curFrame;              // 0x50
    std::int32_t soundId;        // 0x58
    std::int32_t state;          // 0x5C
    std::uint8_t _x60[8];
    std::int32_t textId;         // 0x68
    std::int32_t _x6C;
};

// ---- player --------------------------------------------------------------
// Overlay on the global block at RVA 0x5681C0 (data::g_playerInfo).
// The game defines these as separate globals; offsets match their addresses.
// pistol / thermal / mine ownership and lives live elsewhere (see df_offsets.h).
struct PlayerInfo {
    std::uint8_t code5, code6, code3, code4, code1, code2;   // 0x00
    std::uint8_t dtWeaponPlans, datatape, phrik, navaCard;   // 0x06
    std::uint8_t gasMask, deathStarPlans, goggles, cleats;   // 0x0A
    std::uint8_t ownConcussion, ownCannon;                   // 0x0E
    std::int32_t ammoMines, ammoMissiles, ammoPlasma, ammoDetonators; // 0x10
    std::uint8_t ownMortar, ownFusion, ownAutogun, ownRifle; // 0x20
    std::int32_t ammoShells, ammoPower, ammoEnergy;          // 0x24
    std::uint8_t _x30[4];
    std::uint8_t wearingCleats, yellowKey, blueKey, redKey;  // 0x34
    std::int32_t invincibility;                              // 0x38
    angle14_t yaw;                                           // 0x3C
    std::uint8_t headlamp, unused;                           // 0x3E
    std::int32_t health;                                     // 0x40
    std::int32_t shields;                                    // 0x44
    fixed16_16 battery;                                      // 0x48
};

struct SafeSpot {                // level checkpoint used on respawn
    RSector* sector;             // 0x00
    fixed16_16 x;                // 0x08
    fixed16_16 z;                // 0x0C
    angle14_t yaw;               // 0x10
};

#pragma pack(push, 1)
struct AgentRecord {             // stride 0x37
    char name[0x20];             // 0x00
    std::int32_t selectedMission;// 0x20
    std::int32_t nextMission;    // 0x24
    std::int8_t difficulty;      // 0x28
    std::uint8_t _x29[0xE];
};
#pragma pack(pop)

enum class WeaponId : std::int32_t {
    Fist, Pistol, Rifle, Thermal, Autogun, Fusion, Mortar, Mine, Concussion, Cannon,
};

namespace InputBit {             // bit numbers in data::g_inputBits
inline constexpr int kForward = 2, kBack = 3, kRun = 4, kSlow = 5, kFirePrimary = 6,
    kFireSecondary = 7, kStrafeA = 8, kStrafeB = 9, kCrouch = 10, kUse = 11, kJump = 12;
} // namespace InputBit

namespace Msg {
inline constexpr std::int32_t kFreeTask = -1, kRun = 0, kFree = 1, kTrigger = 7,
    kInstantKill = 0xC, kProjectileDamage = 0x16, kExplosion = 0x17, kPickup = 0x18,
    kWakeUp = 0x19, kInstantKill2 = 0x1A, kMasterOn = 0x1D, kMasterOff = 0x1E;
} // namespace Msg

namespace InfEventBit {
inline constexpr std::uint32_t kEnterSector = 0x4, kLeaveSector = 0x8,
    kNudgeFront = 0x10, kNudgeBack = 0x20;
} // namespace InfEventBit

// ---- layout checks -------------------------------------------------------
#define DF_AT(type, field, off) static_assert(offsetof(type, field) == (off), #type "::" #field)
#define DF_SIZE(type, size) static_assert(sizeof(type) == (size), #type " size")

static_assert(sizeof(void*) == 8, "x64 only");
DF_SIZE(Allocator, 0x38); DF_AT(Allocator, elemSize, 0x20); DF_AT(Allocator, refCount, 0x28);
DF_SIZE(AllocNode, 0x10);

DF_AT(Wax, xScale, 0x10); DF_AT(Wax, animOffsets, 0x20);
DF_AT(WaxAnim, viewOffsets, 0x1C); DF_AT(WaxView, frameOffsets, 0x10);
DF_AT(WaxFrame, cellOffset, 0xC); DF_AT(WaxCell, textureId, 0x16);

DF_SIZE(SecObject, 0x98);
DF_AT(SecObject, type, 0x08); DF_AT(SecObject, entityFlags, 0x0C); DF_AT(SecObject, pos, 0x18);
DF_AT(SecObject, worldWidth, 0x3C); DF_AT(SecObject, transform, 0x44); DF_AT(SecObject, asset, 0x68);
DF_AT(SecObject, frame, 0x70); DF_AT(SecObject, sector, 0x78); DF_AT(SecObject, logics, 0x80);
DF_AT(SecObject, flags, 0x88); DF_AT(SecObject, yaw, 0x8E); DF_AT(SecObject, sectorIndex, 0x92);

DF_SIZE(RWall, 0xE0);
DF_AT(RWall, sector, 0x10); DF_AT(RWall, w0, 0x30); DF_AT(RWall, topTex, 0x50);
DF_AT(RWall, topOffset, 0x80); DF_AT(RWall, length, 0xA8); DF_AT(RWall, infLink, 0xB8);
DF_AT(RWall, flags1, 0xC0); DF_AT(RWall, worldPos0, 0xCC); DF_AT(RWall, angle, 0xD8);

DF_SIZE(RSector, 0xD0);
DF_AT(RSector, vertexCount, 0x14); DF_AT(RSector, walls, 0x30); DF_AT(RSector, floorHeight, 0x38);
DF_AT(RSector, ambient, 0x50); DF_AT(RSector, floorOffset, 0x70); DF_AT(RSector, objectCount, 0x80);
DF_AT(RSector, objectList, 0x88); DF_AT(RSector, secondHeight, 0x98); DF_AT(RSector, infLink, 0xA0);
DF_AT(RSector, flags1, 0xB0); DF_AT(RSector, layer, 0xBC); DF_AT(RSector, maxZ, 0xCC);

DF_SIZE(Logic, 0x38); DF_AT(Logic, obj, 0x18); DF_AT(Logic, taskId, 0x28); DF_AT(Logic, cleanup, 0x30);
DF_SIZE(ProjectileLogic, 0xD8);
DF_AT(ProjectileLogic, damage, 0x3C); DF_AT(ProjectileLogic, speed, 0x6C);
DF_AT(ProjectileLogic, excludeObj, 0x88); DF_AT(ProjectileLogic, endTick, 0xA0);
DF_AT(ProjectileLogic, updateFunc, 0xC0); DF_AT(ProjectileLogic, flags, 0xD0);
DF_SIZE(ItemLogic, 0x68); DF_AT(ItemLogic, flag, 0x48); DF_AT(ItemLogic, maxValue, 0x64);
DF_SIZE(ItemAsset, 0x10);
DF_AT(ActorModule, obj, 0x28);
DF_SIZE(DamageModule, 0xE0); DF_AT(DamageModule, hitPoints, 0xC0); DF_AT(DamageModule, deathEffect, 0xD8);
DF_SIZE(ActorDispatch, 0xB0);
DF_AT(ActorDispatch, moveModule, 0x68); DF_AT(ActorDispatch, nextTick, 0x7C);
DF_AT(ActorDispatch, velocity, 0x90); DF_AT(ActorDispatch, flags, 0xA8);

DF_SIZE(InfLink, 0x28); DF_AT(InfLink, eventMask, 0x10); DF_AT(InfLink, parent, 0x18);
DF_SIZE(InfStop, 0x30); DF_AT(InfStop, sound, 0x18); DF_AT(InfStop, floorTex, 0x20);
DF_SIZE(InfStopMessage, 0x20);
DF_SIZE(InfElevator, 0x80);
DF_AT(InfElevator, key, 0x18); DF_AT(InfElevator, stops, 0x28); DF_AT(InfElevator, nextStop, 0x38);
DF_AT(InfElevator, value, 0x48); DF_AT(InfElevator, sounds, 0x60); DF_AT(InfElevator, flags, 0x78);
DF_SIZE(TriggerTarget, 0x18);
DF_SIZE(Trigger, 0x70);
DF_AT(Trigger, targets, 0x18); DF_AT(Trigger, msg, 0x20); DF_AT(Trigger, enabled, 0x48);
DF_AT(Trigger, soundId, 0x58); DF_AT(Trigger, textId, 0x68);

DF_AT(PlayerInfo, ownCannon, 0x0F); DF_AT(PlayerInfo, ammoMines, 0x10);
DF_AT(PlayerInfo, ammoDetonators, 0x1C); DF_AT(PlayerInfo, ownRifle, 0x23);
DF_AT(PlayerInfo, ammoEnergy, 0x2C); DF_AT(PlayerInfo, redKey, 0x37);
DF_AT(PlayerInfo, yaw, 0x3C); DF_AT(PlayerInfo, health, 0x40); DF_AT(PlayerInfo, battery, 0x48);
DF_AT(SafeSpot, yaw, 0x10);
DF_SIZE(AgentRecord, 0x37); DF_AT(AgentRecord, difficulty, 0x28);

#undef DF_AT
#undef DF_SIZE

} // namespace df::sdk
