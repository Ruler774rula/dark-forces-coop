// Jedi Engine runtime bridge.
//
// Threads: gameplay calls (anything that allocates, moves or messages engine objects)
// run only inside the PlayerUpdateMovement detour, i.e. on the game thread in the
// player task. When CoopManager ticks from KexGameTick (menus, pause) those calls are
// queued for the next game tick or dropped.
//
// Damage authority:
//   enemies  - the host. Clients report their own hits and never damage puppets.
//   players  - environment damage and self splash are local; enemy and teammate damage
//              is decided by the host, which sees it land on the remote player proxy.
#include "game/engine_interface.h"

#include "common/character_library.h"
#include "common/localization.h"
#include "common/logger.h"
#include "common/pattern_scanner.h"
#include "game/sprite_tint.h"
#include "sdk/df_clip_offsets.h"
#include "sdk/df_menu_offsets.h"
#include "sdk/df_offsets.h"
#include "sdk/df_sprite_offsets.h"
#include "ui/game_assets.h"

#include <windows.h>
#include <MinHook.h>

#include <algorithm>
#include <chrono>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <map>
#include <mutex>
#include <numbers>
#include <unordered_map>
#include <unordered_set>
#include <utility>

#ifdef _MSC_VER
#include <intrin.h>
#define DF_RETURN_ADDRESS() reinterpret_cast<std::uintptr_t>(_ReturnAddress())
#else
#define DF_RETURN_ADDRESS() reinterpret_cast<std::uintptr_t>(__builtin_return_address(0))
#endif

namespace df::game {
namespace {
namespace fn = sdk::fn;
namespace clip = sdk::clip;
namespace menu = sdk::menu;
namespace sprite = sdk::sprite;
using sdk::fixed16_16;
using sdk::RSector;
using sdk::RWall;
using sdk::SecObject;

constexpr fixed16_16 kOne = sdk::kFixedOne;
constexpr fixed16_16 kPlayerRadius = 0x1CCCC, kPlayerHeight = 0x5CCCC, kCrouchHeight = 0x30000;
// "Scenery": explosions reach it, player-only INF triggers and pickups ignore it.
constexpr std::uint32_t kProxyFlags = 0x100;
constexpr std::uint32_t kInputFire = (1u << sdk::InputBit::kFirePrimary) | (1u << sdk::InputBit::kFireSecondary);
constexpr std::uint32_t kInputRespawn = 0x840; // the bits PlayerTask checks while dead
// Markers custom maps put in a sector's second flag word (unused by the engine).
constexpr std::uint32_t kSectorRetractingDeck = 1u << 8; // walkway drawn back into its track's south wall
constexpr std::uint32_t kSectorDeathPit = 1u << 20;   // dying here respawns at the last checkpoint
constexpr std::uint32_t kSectorCheckpoint = 1u << 21;
constexpr std::uint32_t kSectorCheckpointYaw = 1u << 18; // bits 9..17 carry checkpoint respawn yaw (0..359 deg)
constexpr int kCheckpointYawShift = 9;
constexpr std::uint32_t kCheckpointYawMask = 0x1FFu << kCheckpointYawShift;
inline std::optional<sdk::angle14_t> checkpointYaw(std::uint32_t flags2) {
    if (!(flags2 & kSectorCheckpoint) || !(flags2 & kSectorCheckpointYaw)) return std::nullopt;
    const auto deg = ((flags2 & kCheckpointYawMask) >> kCheckpointYawShift) % 360u;
    return static_cast<sdk::angle14_t>(((deg * sdk::kAngleFull + 180u) / 360u) & 0x3FFFu);
}
constexpr std::uint32_t kSectorMustClear = 1u << 22;  // enemies placed here all have to die
constexpr std::uint32_t kSectorClearGate = 1u << 23;  // its elevator advances once they have
// Bits 24..27 split marked enemies and gates into independent groups (waves, a boss lair).
constexpr int kClearGroupShift = 24;
constexpr std::uint32_t kClearGroupMask = 0xFu << kClearGroupShift;
constexpr std::uint32_t kSectorBoss = 1u << 28;       // enemies placed here get boss hit points
constexpr std::uint32_t kSectorOffscreen = 1u << 19;   // cull offscreen 3DOs, stabilize distant sprites
constexpr std::uint32_t kSectorFarMeshes = 1u << 29;   // its 3DOs hide from afar while crossing the screen edge
constexpr std::uint32_t kSectorNoWalls = 1u << 10;    // LEV flags1 NO_WALLS: the Hoth ridge sectors
// Every vertex of a far mesh lies within this of its origin on the ground plane, unless
// the mesh sits higher above its sector floor: then that height is its radius.
constexpr double kMeshRadius = 40;
// Far meshes (kSectorFarMeshes) vanish beyond this distance and return inside the second.
constexpr double kMeshHideRange = 600;
constexpr double kMeshShowRange = 570;
// Ground reach of a ridge piece (four rows of the slope).
constexpr double kRidgeReach = 70;
// Rock copies homed in walkable sectors sit their footprint radius above the floor (props
// stand on it): lifted more than this, a mesh is such a copy, which fills gaps only seen
// up close. KEX pays for the whole copy however little of it its window shows: from the
// trench the nine blast-door lintel copies cost 3-4 ms a frame.
constexpr double kCopyLift = 20;
constexpr double kCopyHideRange = 320;
constexpr double kCopyShowRange = 300;
constexpr std::uint32_t kSectorFastCorpses = 1u << 30;
constexpr int kBossHealthFactor = 12;
constexpr std::uint32_t kSectorOpenSky = 1u;          // flags1: the ceiling is the sky
constexpr int kMaxFlight = 14;                        // world units above an open floor
inline std::size_t clearGroup(std::uint32_t flags2) { return (flags2 & kClearGroupMask) >> kClearGroupShift; }
constexpr std::int32_t kProjectileTypes = 19, kEffectTypes = 18;
constexpr std::uint32_t kExplosionPosRva = 0x55E6B8; // no AoB: exact build only
constexpr std::uint32_t kMenuOpenPanelRva = 0x177920; // exact build helper for opening panel [3]
// Custom mission & Vault bonus level (AVENGER) support; offsets for the supported build.
constexpr std::uintptr_t kGobSlotsRva = 0x55E3D0, kFilePathBufferRva = 0x55E410, kModLoadedRva = 0x55F119,
                         kOpenGobRva = 0x08EF20, kLoadLevelListRva = 0x07F8B0, kEngineFreeRva = 0x156B50,
                         kEngineAllocRva = 0x0A7E70, kRefreshSoundsRva = 0x0DB6A0, kVaultLevelFlagRva = 0x55F099;
// Opens the file a cached sound names. kRefreshSoundsRva clears that name for sounds that only the
// previous archive had, and the next level that loads such a sound then passes it a null name.
constexpr std::uintptr_t kOpenCachedFileRva = 0x076840;
// Lists the objects of a sector to draw in the current portal window, and what it reads.
constexpr std::uintptr_t kListSectorObjectsRva = 0x0D3310;
constexpr std::uintptr_t kDrawSpriteRva = 0x0F1AE0;
// Records one opening of the sector being drawn, and the cursor into the list it appends to.
constexpr std::uintptr_t kAddOpeningRva = 0x0D2A50, kOpeningCursorRva = 0x5683A8;
constexpr std::ptrdiff_t kMaxOpenings = 39;           // with 40 the engine draws none of them
// Merges a sector's heights into the player's collision, and the player's feet it compares them with.
constexpr std::uintptr_t kCollideSectorRva = 0x0D5570, kCollideFeetRva = 0x6488C0;
constexpr fixed16_16 kStepHeight = 0x38000;           // 3.5 units, what a player climbs on a real floor
// qsort order of that list: whatever returns negative is drawn first.
constexpr std::uintptr_t kCompareDrawnRva = 0x0D3560;
constexpr std::uintptr_t kDrawListRva = 0x5683E0;     // SecObject*[kDrawListSize]
constexpr std::int32_t kDrawListSize = 128;
constexpr std::uintptr_t kWindowMinXRva = 0x568338, kWindowMaxXRva = 0x568324;
constexpr std::uintptr_t kViewWidthRva = 0x54E6AC, kViewCenterXRva = 0x54C948, kViewFocalXRva = 0x54C950;
constexpr std::uintptr_t kCameraMatrixRva = 0x54C900; // fixed16_16[9], columns are world x, y, z
constexpr std::uintptr_t kLevelArrayRvas[] = {0x707920, 0x707928, 0x707930};
constexpr std::size_t kJabbasShip = 9; // the engine disarms the player there on purpose
constexpr char kMenuItemName[] = "df_coop_mp";
constexpr std::uintptr_t kAutoEndMissionCheck = 0xA383C, kAutoEndMissionRecheck = 0xA3876;
// void(id, isCredits, ...): returns once the cutscene chain starting at id has played.
constexpr std::uintptr_t kPlayCutsceneRva = 0x073010;
constexpr std::uint32_t kArcHammerOutro = 1450, kCredits = 1500;
// The credits roll after the last video and are voted on separately.
constexpr std::uintptr_t kCreditsRva = 0x06E650, kMovieInputRva = 0x072F80, kCreditsInputRva = 0x06E930;
// u8, set by those input handlers to leave the video / the credits.
constexpr std::uintptr_t kMovieSkipRva = 0x70E49D, kCreditsSkipRva = 0x70E49C;
constexpr std::uint16_t kCreditsScreen = 0x8000;
constexpr std::int32_t kGoalsCompleteMessage = 461, kOpenMenuToFinishMessage = 462;
// Sizes of the two functions whose PlayerApplyDamage calls are not enemy melee.
constexpr std::uintptr_t kPlayerTaskSize = 1944, kPlayerMovementSize = 6330;

enum AnimState : std::uint8_t { AnimIdle, AnimWalk, AnimShoot, AnimPain, AnimDead, AnimCrouch };

// Who caused a projectile or explosion. 0..7 is a remote player.
constexpr int kOwnerNone = -1, kOwnerSelf = -2, kOwnerEnemy = -3;

struct Functions {
    fn::KexGameTick_t kexGameTick{};
    fn::PlayerUpdateMovement_t playerUpdateMovement{};
    fn::LevelLoad_t levelLoad{};
    fn::MissionCleanup_t missionCleanup{};
    fn::SectorSendMessage_t sectorSendMessage{};
    fn::WallSendMessage_t wallSendMessage{};
    fn::MissionGoalComplete_t missionGoalComplete{};
    fn::ObjectSendMessage_t objectSendMessage{};
    fn::ObjectFree_t objectFree{};
    fn::ProjectileCreate_t projectileCreate{};
    fn::EffectSpawn_t effectSpawn{};
    fn::PlayerApplyDamage_t playerApplyDamage{};
    fn::PlayerRespawnFromDeathMenu_t respawnFromMenu{};
    fn::ActorAttackFunc_t actorAttack{};
    fn::ActorAttackFunc2_t actorAttack2{};
    fn::ActorIsPlayerVisible_t actorIsPlayerVisible{};
    // called, not hooked
    fn::ObjectAllocate_t objectAllocate{};
    fn::ObjectSetWax_t objectSetWax{};
    fn::SectorAddObject_t sectorAddObject{};
    fn::SectorWhich3D_t sectorWhich3D{};
    fn::SectorWhich2D_t sectorWhich2D{};
    fn::SectorPointInside_t sectorPointInside{};
    fn::FileResolve_t fileResolve{};
    fn::WaxLoad_t waxLoad{};
    fn::LevelSelect_t levelSelect{};
    fn::ProjectileSetDirection_t projectileSetDirection{};
    fn::PlayerResetMotion_t playerResetMotion{};
    fn::PlayerSetSector_t playerSetSector{};
    fn::PlayerRequestWeapon_t playerRequestWeapon{};
    fn::WeaponSetImmediate_t weaponSetImmediate{};
    fn::LevelFindSafeSpot_t findSafeSpot{};
    fn::HudMessage_t hudMessage{};
    void (*playCutscene)(std::uint32_t, std::uint64_t, std::uint64_t){};
    void (*playCredits)(std::uint64_t, std::uint64_t){};
    bool (*movieInput)(const void*){};
    bool (*creditsInput)(const void*){};
    void* (*openCachedFile)(const char*){};
    fn::ElevatorUpdatePosition_t elevatorUpdatePosition{};
    fn::ElevatorStartMoving_t elevatorStartMoving{};
    fn::ActorHandleMessage_t actorHandleMessage{};
    fn::ActorDamageFunc_t actorDamageFunc{};
    fn::PlayerTask_t playerTask{};
    // main menu: optional, see df_menu_offsets.h
    menu::fn::MenuItemTemplateInit_t menuItemInit{};
    menu::fn::MenuItemTemplateDestroy_t menuItemDestroy{};
    menu::fn::KexStrAssign_t kexStrAssign{};
    menu::fn::MenuPanelAddItem_t menuAddItem{};
    menu::fn::MenuPanelRebuild_t menuRebuild{};
    menu::fn::MenuCloseAll_t menuCloseAll{};
    menu::fn::TitleDraw_t titleDraw{};
    menu::fn::VoiceLanguageCode_t voiceLanguageCode{};
    menu::fn::CvarBool_t cvarBool{};
    sprite::RegisterCell_t registerWaxCell{};
    sprite::DecodeCell_t decodeWaxCell{};
    sprite::ReadFile_t readGameFile{};
    // optional native TAB/PDA automap draw functions
    fn::AutomapDrawPlayer_t automapDrawPlayer{};
    fn::AutomapDrawLine_t automapDrawLine{};
    fn::AutomapDrawCircle_t automapDrawCircle{};
    fn::AutomapDrawDot_t automapDrawDot{};
    // optional live co-op pause/audio hooks
    fn::AudioPauseAll_t audioPauseAll{};
    fn::AudioResumeAll_t audioResumeAll{};
    fn::PlayerReadInput_t playerReadInput{};
    // optional 64-bit 3DO frustum clipper fix
    clip::ClipFlat_t clipFlat{};
    clip::ClipTextured_t clipTextured{};
    clip::ClipGouraud_t clipGouraud{};
    clip::ClipTexGouraud_t clipTexGouraud{};
    clip::ClipToWalls_t clipToWalls{};
    std::int32_t (*listSectorObjects)(RSector*, void*, std::uint8_t*){};
    bool (*collideSector)(RSector*, std::uint8_t){};
    void (*drawSprite)(const sdk::WaxFrame*, SecObject*){};
    void (*addOpening)(void*, float, float, float, float, std::int32_t, std::int32_t){};
    int (*compareDrawn)(SecObject* const*, SecObject* const*){};
};

struct Globals {
    std::uint8_t *paused{}, *playerDead{}, *endMission{}, *missionCompleted{}, *goals{};
    std::int32_t *gameMode{}, *levelIndex{}, *levelCount{}, *agentIndex{}, *sectorCount{};
    std::uint32_t *curTick{}, *inputBits{}, *invulnUntilTick{};
    std::int32_t *msg{}, *msgArg1{}, *msgArg2{};
    SecObject** msgEntity{};
    sdk::AgentRecord* agents{};
    RSector** sectors{};
    RSector** completeSector{};
    SecObject** playerObject{};
    std::int32_t *eyeX{}, *eyeY{}, *eyeZ{};
    sdk::PlayerInfo* info{};
    std::int32_t *health{}, *shields{}, *playerPitch{}, *playerYPos{}, *velX{}, *velY{}, *velZ{}, *curWeapon{}, *lives{};
    std::int16_t* playerYaw{};
    sdk::SafeSpot** safeSpot{};
    char *filePath{}, *hudText{};
    const std::uint8_t* levelPalette{};
    std::uint32_t* hudExpire{};
    std::int32_t *hudPriority{}, *hudDirty{};
    sdk::Allocator** elevators{};
    sdk::Vec3Fx* explosionPos{}; // may stay null on an unknown build
    // optional, see df_menu_offsets.h
    std::byte** mainMenuPanel{};
    void **menuCurrent{}, **menuNext{};
    void** rhi{};
    std::byte** titleTexture{};
    std::uint8_t *inTitle{}, *skipBriefing{}, *cutscenes{}, *pistol{}, *abortToMenu{};
    std::int32_t* menuStartLevel{};
    // optional TAB automap globals
    std::uint8_t *automapActive{}, *pdaActive{}, *automapPalette{};
    std::int32_t *remasterMode{}, *mapScreenCx{}, *mapScreenCy{}, *mapX0{}, *mapZ0{}, *mapAllLayers{}, *mapLayer{}, *mapZoom{};
    float *mapScaleX{}, *mapScaleY{};
    // optional live co-op pause globals
    std::uint8_t* playerFrozen{};
    std::uint32_t* promptCount{};
    // optional 64-bit 3DO frustum clipper globals
    const float *clipXSlope0{}, *clipXSlope1{};
    const fixed16_16 *clipYTop{}, *clipYBot{};
    const std::int32_t* renderMode{};
    const std::uint8_t* flatNearFlag{};
};

struct Enemy {
    SecObject* obj{}; // null once the engine frees it
    sdk::ActorDispatch* actor{}; // null for bosses and specials
    net::Vec3 lastPos{};
    std::int32_t lastSector{-1};
    bool killed{};
    bool mustClear{};
    std::uint8_t group{};
    bool boss{};     // hit-point boss: faster, never pushed back, hunts through its caves
    bool hunting{};  // the boss has noticed somebody
    bool reinforcement{}, deployed{};
    bool lair{};     // spawned in a boss lair; set on every peer, unlike `boss`
    std::chrono::steady_clock::time_point nextRoute{}, lastStep{};
    sdk::Vec3Fx step{};
    RSector* stepSector{};
    const RWall* door{};
    fixed16_16 startHp{};
};
struct CustomSprite {
    net::CharacterId id{};
    std::filesystem::path path;
    bool failed{}; // not loadable in this level
};
struct Remote {
    SecObject* obj{};
    std::uint8_t playerId{}, sprite{};
    std::uint16_t health{};
    std::uint32_t painUntil{}, diedAt{};
    net::Identity identity;
    bool alive{true};
};
struct Generator {
    SecObject* obj{};
    std::int32_t* remaining{}; // 0 parks the generator task
    std::int32_t saved{};
};
struct PendingShot {
    sdk::ProjectileLogic* proj{};
    std::uint8_t type{};
    net::Vec3 pos{};
};
struct EffectOwner { fixed16_16 x{}, z{}; int owner{kOwnerNone}; std::uint32_t tick{}; };

template<class T, class F>
void forEachElement(sdk::Allocator* list, F&& f) {
    if (!list) return;
    // head/next only: the iter cursor belongs to the engine.
    unsigned guard = 0;
    for (auto* node = list->head; node && guard < 8192; node = node->next, ++guard) f(static_cast<T*>(node->payload()));
}

template<class F>
void forEachLogic(SecObject* obj, F&& f) {
    forEachElement<sdk::Logic*>(obj->logics, [&](sdk::Logic** slot) { if (*slot) f(*slot); });
}

sdk::ItemLogic* itemLogic(SecObject* obj) {
    sdk::ItemLogic* item{};
    forEachLogic(obj, [&](sdk::Logic* logic) {
        if (logic->type == sdk::LogicType::Item) item = reinterpret_cast<sdk::ItemLogic*>(logic);
    });
    return item;
}

std::int32_t& projField(sdk::ProjectileLogic* proj, std::size_t offset) {
    return *reinterpret_cast<std::int32_t*>(reinterpret_cast<std::byte*>(proj) + offset);
}

std::uint16_t wholeUnits(fixed16_16 value) {
    if (value <= 0) return 0;
    return static_cast<std::uint16_t>(std::min<std::int64_t>((std::int64_t(value) + 0xFFFF) >> 16, 0xFFFF));
}

std::uint16_t angle(int value) { return static_cast<std::uint16_t>(value & (sdk::kAngleFull - 1)); }
sdk::Vec3Fx toFx(const net::Vec3& v) { return {v.x, v.y, v.z}; }
net::Vec3 toNet(const sdk::Vec3Fx& v) { return {v.x, v.y, v.z}; }

// Leading valid frames shared by every view, so a view-dependent lookup cannot miss.
int waxFrames(const sdk::Wax* wax, int anim) {
    if (!wax || anim < 0 || anim >= 32 || !wax->animOffsets[anim]) return 0;
    const auto* base = reinterpret_cast<const std::byte*>(wax);
    const auto* header = reinterpret_cast<const sdk::WaxAnim*>(base + wax->animOffsets[anim]);
    int count = 32;
    for (const auto viewOffset : header->viewOffsets) {
        if (!viewOffset) return 0;
        const auto* view = reinterpret_cast<const sdk::WaxView*>(base + viewOffset);
        int n = 0;
        while (n < count && view->frameOffsets[n]) ++n;
        count = n;
    }
    return count;
}

// True when the sequence has a picture per viewing angle. Attack sequences usually do not: they
// share one view, drawn facing whoever looks at it from any side.
bool waxDirectional(const sdk::Wax* wax, int anim) {
    if (!wax || anim < 0 || anim >= 32 || !wax->animOffsets[anim]) return false;
    const auto* header = reinterpret_cast<const sdk::WaxAnim*>(reinterpret_cast<const std::byte*>(wax) + wax->animOffsets[anim]);
    for (const auto viewOffset : header->viewOffsets) {
        if (viewOffset != header->viewOffsets[0]) return true;
    }
    return false;
}

bool linksListen(sdk::Allocator* links, std::uint32_t event) {
    bool found = false;
    forEachElement<sdk::InfLink>(links, [&](sdk::InfLink* link) {
        const bool events = !event || static_cast<std::int32_t>(event) < 0 || (link->eventMask & event);
        found |= events && link->taskId && (link->entityMask & sdk::EntityFlag::kPlayer);
    });
    return found;
}

class EngineBridge;
EngineBridge* g_bridge{};

struct WaxTint {
    net::Color color;
    std::array<std::uint8_t, 256> indices;
    std::uint64_t paletteHash;
    net::CharacterId character{}; // the player's own WAX: file names say nothing about its content
};
thread_local const WaxTint* activeWaxTint{};

class EngineBridge final : public IEngineBridge {
public:
    EngineBridge(GameTick onTick, void* context) : onTick_(onTick), context_(context) {}

    // ---- startup -----------------------------------------------------------
    bool installHooks() override {
        if (!installed_.empty()) return true;
        status_.clear();
        base_ = reinterpret_cast<std::uintptr_t>(GetModuleHandleW(nullptr));
        const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base_);
        const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(base_ + dos->e_lfanew);
        exactBuild_ = nt->FileHeader.TimeDateStamp == sdk::kPeTimestamp;
        status_.push_back({english(Text::DebugGameBuild), exactBuild_,
            exactBuild_ ? Text::DebugBuildMatch : Text::DebugOtherBuild, Text::DebugGameBuild});

        const PatternScanner scanner = PatternScanner::mainText();
        bool complete = true;
        // Everything is resolved before any hook rewrites the bytes being scanned.
        auto code = [&](auto& out, const sdk::Pattern& p) {
            const auto* match = scanner.findUnique(p.ida);
            auto address = reinterpret_cast<std::uintptr_t>(match);
            const bool ok = match && (!exactBuild_ || address == base_ + p.rva);
            if (!ok) address = 0;
            out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(address);
            status_.push_back({p.name, ok, ok ? Text::DebugResolved : match ? Text::DebugUnexpectedRva : Text::DebugSignatureMissing});
            complete &= ok;
        };
        unsigned globals = 0, failedGlobals = 0;
        auto data = [&](auto& out, const sdk::DataPattern& p) {
            const auto* match = scanner.findUnique(p.ida);
            std::uintptr_t address = match ? sdk::resolveData(match, p) : 0;
            if (exactBuild_ && address != base_ + p.rva) {
                // Same binary, so the recorded RVA is authoritative.
                Logger::instance().write(LogLevel::warning, std::string("Using recorded RVA for ") + p.name);
                address = base_ + p.rva;
            }
            out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(address);
            ++globals;
            if (!address) {
                ++failedGlobals;
                complete = false;
                status_.push_back({p.name, false, Text::DebugGlobalSignatureMissing});
            }
        };

#define DF_FN(member, name) code(f_.member, sdk::pat::name)
        DF_FN(kexGameTick, KexGameTick);
        DF_FN(playerUpdateMovement, PlayerUpdateMovement);
        DF_FN(levelLoad, LevelLoad);
        DF_FN(missionCleanup, MissionCleanup);
        DF_FN(sectorSendMessage, SectorSendMessage);
        DF_FN(wallSendMessage, WallSendMessage);
        DF_FN(missionGoalComplete, MissionGoalComplete);
        DF_FN(objectSendMessage, ObjectSendMessage);
        DF_FN(objectFree, ObjectFree);
        DF_FN(projectileCreate, ProjectileCreate);
        DF_FN(effectSpawn, EffectSpawn);
        DF_FN(playerApplyDamage, PlayerApplyDamage);
        DF_FN(respawnFromMenu, PlayerRespawnFromDeathMenu);
        DF_FN(actorAttack, ActorAttackFunc);
        DF_FN(actorAttack2, ActorAttackFunc2);
        DF_FN(actorIsPlayerVisible, ActorIsPlayerVisible);
        DF_FN(objectAllocate, ObjectAllocate);
        DF_FN(objectSetWax, ObjectSetWax);
        DF_FN(sectorAddObject, SectorAddObject);
        DF_FN(sectorWhich3D, SectorWhich3D);
        DF_FN(sectorWhich2D, SectorWhich2D);
        DF_FN(sectorPointInside, SectorPointInside);
        DF_FN(fileResolve, FileResolve);
        DF_FN(waxLoad, WaxLoad);
        DF_FN(levelSelect, LevelSelect);
        DF_FN(projectileSetDirection, ProjectileSetDirection);
        DF_FN(playerResetMotion, PlayerResetMotion);
        DF_FN(playerSetSector, PlayerSetSector);
        DF_FN(playerRequestWeapon, PlayerRequestWeapon);
        DF_FN(weaponSetImmediate, WeaponSetImmediate);
        if (const auto* match = scanner.findUnique(sdk::pat::LevelFindSafeSpot.ida))
            f_.findSafeSpot = reinterpret_cast<fn::LevelFindSafeSpot_t>(const_cast<std::byte*>(match));
        DF_FN(hudMessage, HudMessage);
        DF_FN(elevatorUpdatePosition, ElevatorUpdatePosition);
        DF_FN(elevatorStartMoving, ElevatorStartMoving);
        DF_FN(actorHandleMessage, ActorHandleMessage);
        DF_FN(actorDamageFunc, ActorDamageFunc);
        DF_FN(playerTask, PlayerTask);
#undef DF_FN

#define DF_DATA(member, name) data(g_.member, sdk::data::name)
        DF_DATA(paused, g_paused);
        DF_DATA(playerDead, g_playerDead);
        DF_DATA(endMission, g_endMission);
        DF_DATA(missionCompleted, g_missionCompleted);
        DF_DATA(goals, g_goals);
        DF_DATA(gameMode, g_gameMode);
        DF_DATA(levelIndex, g_levelIndex);
        DF_DATA(levelCount, g_levelCount);
        DF_DATA(agentIndex, g_agentIndex);
        DF_DATA(agents, g_agentRecords);
        DF_DATA(sectorCount, g_sectorCount);
        DF_DATA(sectors, g_sectors);
        DF_DATA(completeSector, g_completeSector);
        DF_DATA(curTick, g_curTick);
        DF_DATA(inputBits, g_inputBits);
        DF_DATA(invulnUntilTick, g_invulnUntilTick);
        DF_DATA(msg, g_msg);
        DF_DATA(msgArg1, g_msgArg1);
        DF_DATA(msgArg2, g_msgArg2);
        DF_DATA(msgEntity, g_msgEntity);
        DF_DATA(playerObject, g_playerObject);
        DF_DATA(eyeX, g_eyePosX);
        DF_DATA(eyeY, g_eyePosY);
        DF_DATA(eyeZ, g_eyePosZ);
        DF_DATA(info, g_playerInfo);
        DF_DATA(health, g_health);
        DF_DATA(shields, g_shields);
        DF_DATA(lives, g_lives);
        DF_DATA(playerYaw, g_playerYaw);
        DF_DATA(playerPitch, g_playerPitch);
        DF_DATA(playerYPos, g_playerYPos);
        DF_DATA(velX, g_playerVelX);
        DF_DATA(velY, g_playerVelY);
        DF_DATA(velZ, g_playerVelZ);
        DF_DATA(curWeapon, g_curWeapon);
        DF_DATA(safeSpot, g_safeSpot);
        DF_DATA(filePath, g_filePath);
        DF_DATA(hudText, g_hudText);
        DF_DATA(hudExpire, g_hudTextExpireTick);
        DF_DATA(hudPriority, g_hudTextPriority);
        DF_DATA(hudDirty, g_hudTextDirty);
        DF_DATA(elevators, g_elevators);
#undef DF_DATA
        if (exactBuild_) g_.explosionPos = reinterpret_cast<sdk::Vec3Fx*>(base_ + kExplosionPosRva);
        resolveMenu(scanner); // optional: never affects `complete`
        resolveAutomap(scanner); // optional: never affects `complete`
        resolveLivePause(scanner); // optional: never affects `complete`
        resolveSpriteTint(scanner);
        resolveClip3D(scanner);
        status_.push_back({english(Text::DebugGlobals), failedGlobals == 0,
            Text::DebugGlobalsResolved, Text::DebugGlobals, globals - failedGlobals, globals});

        if (!complete) {
            // A partial hook set would desynchronise peers or crash: stay passive.
            status_.push_back({english(Text::DebugCoopHooks), false, Text::DebugUnresolvedSymbols, Text::DebugCoopHooks});
            Logger::instance().write(LogLevel::error, "Jedi engine bindings incomplete; hooks not installed");
            return false;
        }

        g_bridge = this;
        bool ok = true;
        auto hook = [&](Text title, auto& target, auto detour) {
            auto* address = reinterpret_cast<void*>(target);
            void* original{};
            const bool created = MH_CreateHook(address, reinterpret_cast<void*>(detour), &original) == MH_OK;
            if (created) {
                target = reinterpret_cast<std::remove_reference_t<decltype(target)>>(original);
                installed_.push_back(address);
            }
            ok &= created && MH_QueueEnableHook(address) == MH_OK;
            status_.push_back({english(title), created, created ? Text::DebugHooked : Text::DebugHookCreateFailed, title});
        };
        playerTaskStart_ = reinterpret_cast<std::uintptr_t>(f_.playerTask);
        movementStart_ = reinterpret_cast<std::uintptr_t>(f_.playerUpdateMovement);
        damageFuncAddress_ = reinterpret_cast<std::uintptr_t>(f_.actorDamageFunc);
        hook(Text::DebugMenuTick, f_.kexGameTick, &hookKexGameTick);
        hook(Text::DebugGameTick, f_.playerUpdateMovement, &hookPlayerUpdateMovement);
        hook(Text::DebugLevelLoad, f_.levelLoad, &hookLevelLoad);
        hook(Text::DebugLevelCleanup, f_.missionCleanup, &hookMissionCleanup);
        hook(Text::DebugSectorTriggers, f_.sectorSendMessage, &hookSectorSendMessage);
        hook(Text::DebugWallTriggers, f_.wallSendMessage, &hookWallSendMessage);
        hook(Text::DebugMissionGoals, f_.missionGoalComplete, &hookMissionGoalComplete);
        hook(Text::DebugDamagePickups, f_.objectSendMessage, &hookObjectSendMessage);
        hook(Text::DebugObjectFree, f_.objectFree, &hookObjectFree);
        hook(Text::DebugProjectiles, f_.projectileCreate, &hookProjectileCreate);
        hook(Text::DebugExplosions, f_.effectSpawn, &hookEffectSpawn);
        hook(Text::DebugPlayerDamage, f_.playerApplyDamage, &hookPlayerApplyDamage);
        hook(Text::DebugDeathMenu, f_.respawnFromMenu, &hookRespawnFromMenu);
        hook(Text::DebugEnemyRanged, f_.actorAttack, &hookActorAttack);
        hook(Text::DebugEnemyMelee, f_.actorAttack2, &hookActorAttack2);
        hook(Text::DebugEnemySight, f_.actorIsPlayerVisible, &hookActorIsPlayerVisible);
        if (automapReady_ && f_.automapDrawPlayer) {
            hook(Text::DebugAutomapPlayer, f_.automapDrawPlayer, &hookAutomapDrawPlayer);
        }
        if (livePauseReady_) {
            hook(Text::DebugAudioPause, f_.audioPauseAll, &hookAudioPauseAll);
            hook(Text::DebugAudioResume, f_.audioResumeAll, &hookAudioResumeAll);
            hook(Text::DebugPauseInput, f_.playerReadInput, &hookPlayerReadInput);
        }
        if (titleBgReady_ && f_.titleDraw) {
            hook(Text::DebugTitleDraw, f_.titleDraw, &hookTitleDraw);
        }
        if (exactBuild_ && f_.cvarBool) {
            hook(Text::DebugMissionEnding, f_.cvarBool, &hookCvarBool);
            hook(Text::DebugCompletionMessages, f_.hudMessage, &hookHudMessage);
        }
        if (exactBuild_ && g_.cutscenes && g_.abortToMenu) {
            f_.playCutscene = reinterpret_cast<decltype(f_.playCutscene)>(base_ + kPlayCutsceneRva);
            hook(Text::DebugMissionEnding, f_.playCutscene, &hookPlayCutscene);
            f_.playCredits = reinterpret_cast<decltype(f_.playCredits)>(base_ + kCreditsRva);
            f_.movieInput = reinterpret_cast<decltype(f_.movieInput)>(base_ + kMovieInputRva);
            f_.creditsInput = reinterpret_cast<decltype(f_.creditsInput)>(base_ + kCreditsInputRva);
            hook(Text::DebugMissionEnding, f_.playCredits, &hookPlayCredits);
            hook(Text::DebugMissionEnding, f_.movieInput, &hookMovieInput);
            hook(Text::DebugMissionEnding, f_.creditsInput, &hookCreditsInput);
            endingHooked_ = ok;
        }
        if (exactBuild_) {
            f_.openCachedFile = reinterpret_cast<decltype(f_.openCachedFile)>(base_ + kOpenCachedFileRva);
            hook(Text::DebugSoundFileGuard, f_.openCachedFile, &hookOpenCachedFile);
            f_.listSectorObjects = reinterpret_cast<decltype(f_.listSectorObjects)>(base_ + kListSectorObjectsRva);
            hook(Text::DebugClip3D, f_.listSectorObjects, &hookListSectorObjects);
            f_.drawSprite = reinterpret_cast<decltype(f_.drawSprite)>(base_ + kDrawSpriteRva);
            hook(Text::DebugClip3D, f_.drawSprite, &hookDrawSprite);
            f_.addOpening = reinterpret_cast<decltype(f_.addOpening)>(base_ + kAddOpeningRva);
            hook(Text::DebugClip3D, f_.addOpening, &hookAddOpening);
            f_.compareDrawn = reinterpret_cast<decltype(f_.compareDrawn)>(base_ + kCompareDrawnRva);
            hook(Text::DebugClip3D, f_.compareDrawn, &hookCompareDrawn);
            f_.collideSector = reinterpret_cast<decltype(f_.collideSector)>(base_ + kCollideSectorRva);
            hook(Text::DebugSectorTriggers, f_.collideSector, &hookCollideSector);
        }
        if (spriteTintReady_) {
            hook(Text::DebugSpriteRegistration, f_.registerWaxCell, &hookRegisterWaxCell);
            hook(Text::DebugSpriteDecode, f_.decodeWaxCell, &hookDecodeWaxCell);
            hook(Text::DebugSpriteTextureRead, f_.readGameFile, &hookReadGameFile);
        }
        if (clip3dReady_) {
            hook(Text::DebugClip3D, f_.clipFlat, &hookClipFlat);
            hook(Text::DebugClip3D, f_.clipTextured, &hookClipTextured);
            hook(Text::DebugClip3D, f_.clipGouraud, &hookClipGouraud);
            hook(Text::DebugClip3D, f_.clipTexGouraud, &hookClipTexGouraud);
        }
        if (f_.clipToWalls) hook(Text::DebugClip3D, f_.clipToWalls, &hookClipToWalls);
        ok &= MH_ApplyQueued() == MH_OK;
        if (!ok) {
            Logger::instance().write(LogLevel::error, "MinHook failed; removing engine hooks");
            uninstallHooks();
            status_.push_back({english(Text::DebugCoopHooks), false, Text::DebugHookFailed, Text::DebugCoopHooks});
            return false;
        }
        Logger::instance().write(LogLevel::info, "Jedi engine hooks installed");
        return true;
    }

    void uninstallHooks() override {
        restoreSkips();
        setOpenMultiplayerCallback({});
        // Hooks are only disabled: a detour may still be returning through its trampoline.
        for (auto* address : installed_) MH_DisableHook(address);
        installed_.clear();
    }

    std::vector<HookStatus> hookStatus() const override { return status_; }

    // ---- main menu ---------------------------------------------------------
    void setCharacterResolver(CharacterResolver resolver) override { characterResolver_ = std::move(resolver); }

    void setOpenMultiplayerCallback(std::function<void()> callback) override {
        std::scoped_lock lock(callbackMutex_);
        openMultiplayer_ = std::move(callback);
    }

    bool returnToMainMenu() override {
        if (installed_.empty() || loading_ || !g_.abortToMenu || *g_.gameMode != 1) return false;
        restoreSkips();
        closeMenus();
        *g_.endMission = 1;
        *g_.abortToMenu = 1;
        Logger::instance().write(LogLevel::info, "Returning to the main menu");
        return true;
    }

    bool playEnding() override {
        if (installed_.empty() || loading_ || !endingHooked_ || !g_.missionCompleted || *g_.gameMode != 1) return false;
        restoreSkips();
        closeMenus();
        endingPending_ = true;
        *g_.missionCompleted = 1;
        *g_.endMission = 1;
        Logger::instance().write(LogLevel::info, "Playing the campaign ending");
        return true;
    }
    bool endingPlaying() const override { return endingPending_.load() || endingRunning_.load(); }

    Cutscene cutscene() const override { return {cutsceneId_.load(), skipRequested_.load()}; }
    void setCutsceneVoting(bool voting) override { cutsceneVoting_ = voting; }
    void skipCutscene() override {
        const auto id = cutsceneId_.load();
        if (!id || !endingHooked_) return;
        skipGranted_ = true;
        *reinterpret_cast<std::uint8_t*>(base_ + ((id & kCreditsScreen) ? kCreditsSkipRva : kMovieSkipRva)) = 1;
    }

    void completeMissionForTest() override {
        if (!installed_.empty() && g_.missionCompleted && *g_.gameMode == 1) *g_.missionCompleted = 1;
    }

    void openMainMenu() override {
        if (exactBuild_ && !installed_.empty()) openMainMenuPending_.store(true, std::memory_order_release);
    }

    // ---- local state -------------------------------------------------------
    LocalPlayerSnapshot localPlayer() const override {
        LocalPlayerSnapshot s;
        s.loading = loading_;
        s.levelInstance = levelInstance_;
        s.mapId = mapId_;
        if (installed_.empty()) return s;
        s.inMainMenu = g_.inTitle && *g_.inTitle && *g_.gameMode != 1;
        s.pauseMenuOpen = coopPauseMenuOpen_.load(std::memory_order_acquire) ||
                          (menuLaunchReady_ && *g_.gameMode == 1 && (*g_.menuCurrent || *g_.menuNext)) ||
                          (g_.promptCount && *g_.promptCount != 0);
        s.levelIndex = (avengerActive_ && *g_.levelIndex == 1)
            ? net::kAvengerLevelIndex
            : static_cast<std::uint8_t>(std::clamp(*g_.levelIndex - 1, 0, int(net::kCampaignLevelCount) - 1));
        if (const auto* agent = currentAgent()) s.difficulty = static_cast<std::uint8_t>(std::clamp<int>(agent->difficulty, 0, 2));
        if (!levelReady() || !player()->sector) return s;
        s.loaded = true;
        s.missionComplete = g_.missionCompleted && *g_.missionCompleted != 0;
        const SecObject* obj = player();
        auto& p = s.player;
        p.pos = toNet(obj->pos);
        p.vel = {*g_.velX, *g_.velY, *g_.velZ};
        p.yaw = angle(*g_.playerYaw);
        p.pitch = angle(*g_.playerPitch);
        p.sectorId = sectorIndex(obj->sector);
        p.weaponId = static_cast<std::uint8_t>(std::clamp(*g_.curWeapon, 0, 255));
        p.health = static_cast<std::uint16_t>(std::clamp(*g_.health, 0, 0xFFFF));
        p.shields = static_cast<std::uint16_t>(std::clamp(*g_.shields, 0, 0xFFFF));
        const bool dead = *g_.playerDead != 0;
        const auto input = *g_.inputBits;
        const bool firing = !dead && (input & kInputFire);
        p.flags = static_cast<std::uint8_t>(net::InLevel | (dead ? 0 : net::Alive) | (firing ? net::Firing : 0));
        const bool moving = movedHorizontally_.load(std::memory_order_relaxed);
        p.animState = dead ? AnimDead : firing ? AnimShoot : (input & (1u << sdk::InputBit::kCrouch)) ? AnimCrouch :
            moving ? AnimWalk : AnimIdle;
        return s;
    }

    // ---- custom missions ----------------------------------------------------
    // What "-u<file>.gob" does at start-up, done from the menu: put the archive in search
    // slot 0 (it overrides every shipped one) and read the level list again.
    bool selectMap(const std::string& id, const std::filesystem::path& gob) override {
        if (id == mapId_) return true;
        // Same conditions as a menu launch: main thread, game thread parked in the title loop.
        if (installed_.empty() || loading_ || !exactBuild_ || !menuLaunchReady_ || mainThread_ != GetCurrentThreadId() ||
            !*g_.inTitle || *g_.gameMode == 1 || *g_.menuStartLevel > 0) return false;

        auto at = [&](std::uintptr_t rva) { return base_ + rva; };
        auto*& slot = *reinterpret_cast<GobArchive**>(at(kGobSlotsRva));
        auto& modFlag = *reinterpret_cast<std::uint8_t*>(at(kModLoadedRva));

        GobArchive* archive{};
        if (!id.empty()) {
            std::string path;
            try {
                path = gob.string(); // the engine opens it with fopen
            } catch (const std::exception&) {
                return false;
            }
            auto* buffer = reinterpret_cast<char*>(at(kFilePathBufferRva));
            if (path.empty() || path.size() >= MAX_PATH) return false;
            std::memcpy(buffer, path.c_str(), path.size() + 1);
            archive = reinterpret_cast<GobArchive* (*)(void*)>(at(kOpenGobRva))(nullptr);
            if (!archive) {
                Logger::instance().write(LogLevel::error, "The game could not open the map: " + path);
                return false;
            }
        }

        if (mapId_.empty()) { // keep whatever -u mounted, to put it back later
            startupArchive_ = slot;
            startupModFlag_ = modFlag;
        } else {
            freeArchive(slot);
        }
        slot = archive ? archive : startupArchive_;
        modFlag = archive ? 1 : startupModFlag_;
        mapId_ = id;
        // Cached sounds remember their archive slot (">GOB0FILE12>"): look them all up again, as
        // the engine does after changing archives, or the next one played reads a freed archive.
        reinterpret_cast<void (*)()>(at(kRefreshSoundsRva))();
        reloadLevelList();
        Logger::instance().write(LogLevel::info, id.empty() ? std::string("Campaign restored")
            : "Custom map mounted, levels: " + std::to_string(*g_.levelCount));
        return true;
    }

    struct GobArchive { // as built by the engine's GOB reader
        void* data;
        std::size_t size;
        void* stream;
        std::uint32_t count;
        void* directory;
    };

    void* engineAlloc(std::size_t bytes) const {
        return reinterpret_cast<void* (*)(std::size_t)>(base_ + kEngineAllocRva)(bytes);
    }

    void engineFree(void* memory) const {
        if (memory) reinterpret_cast<void (*)(void*, const char*, int)>(base_ + kEngineFreeRva)(memory, "df_coop", 0);
    }

    // Swaps slot 0 of g_levelNames between "SECBASE" and "AVENGER" (matching kexDarkVaultPlayable 0x17CE40)
    // so the Vault's playable prototype level (already mounted in extras.gob) launches seamlessly.
    bool setAvengerSlot(bool enable) {
        if (enable == avengerActive_) return true;
        if (!exactBuild_ || !mapId_.empty() || !g_.levelCount || *g_.levelCount < 1) return false;
        auto** names = *reinterpret_cast<char***>(base_ + kLevelArrayRvas[1]);
        if (!names) return false;
        const char* target = enable ? "AVENGER" : "SECBASE";
        const std::size_t len = std::strlen(target) + 1;
        auto* copy = static_cast<char*>(engineAlloc(len));
        if (!copy) return false;
        std::memcpy(copy, target, len);
        engineFree(names[0]);
        names[0] = copy;
        *reinterpret_cast<std::uint8_t*>(base_ + kVaultLevelFlagRva) = enable ? 1 : 0;
        avengerActive_ = enable;
        Logger::instance().write(LogLevel::info, enable ? "Vault level mounted: AVENGER (El Vengador)"
                                                        : "Campaign slot 0 restored: SECBASE");
        return true;
    }

    void freeArchive(GobArchive* archive) const {
        if (!archive) return;
        engineFree(archive->directory);
        engineFree(archive->data);
        if (archive->stream) {
            // First virtual: deleting destructor.
            (**reinterpret_cast<void (***)(void*, int)>(archive->stream))(archive->stream, 1);
        }
        engineFree(archive);
    }

    void reloadLevelList() {
        const int count = *g_.levelCount;
        for (const auto rva : kLevelArrayRvas) {
            auto**& array = *reinterpret_cast<void***>(base_ + rva);
            if (!array) continue;
            for (int i = 0; i < count; ++i) engineFree(array[i]);
            engineFree(array);
            array = nullptr;
        }
        *g_.levelCount = 0;
        *reinterpret_cast<std::uint8_t*>(base_ + kVaultLevelFlagRva) = 0;
        avengerActive_ = false;
        reinterpret_cast<std::uint8_t (*)(std::uint64_t)>(base_ + kLoadLevelListRva)(0);
    }

    std::vector<EngineEvent> drainLocalEvents() override { return std::exchange(events_, {}); }

    bool loadLevel(std::uint8_t index, std::uint8_t difficulty) override {
        if (installed_.empty() || loading_ || index >= net::kLevelNames.size()) return false;
        const bool wantAvenger = (index == net::kAvengerLevelIndex);
        if (wantAvenger) {
            if (!setAvengerSlot(true)) return false;
            avengerLaunchPending_ = true;
        } else if (avengerActive_) {
            avengerLaunchPending_ = false;
            setAvengerSlot(false);
        }
        const int number = wantAvenger ? 1 : (index + 1);
        const auto skill = static_cast<std::int8_t>(std::min<int>(difficulty, 2));
        if (*g_.gameMode != 1) return launchFromMenu(number, skill);

        char text[96];
        if (!player() || number > *g_.levelCount) return deferWarp(number);
        // Difficulty filters which objects the level loads, so set it first.
        if (auto* agent = currentAgent()) agent->difficulty = skill;
        std::snprintf(text, sizeof text, "Level warp: %d -> %d%s, difficulty %d", *g_.levelIndex, number,
                      wantAvenger ? " (AVENGER)" : "", int(skill));
        Logger::instance().write(LogLevel::info, text);
        lastDeferredWarp_ = 0;
        // The engine's mission sequence only moves on a completed mission, so after a jump it
        // no longer matches the level being played and cannot be used to advance.
        const bool naturalAdvance = !wantAvenger && !avengerActive_ && !sequenceShifted_ && g_.missionCompleted &&
                                    *g_.missionCompleted != 0 && number == *g_.levelIndex + 1;
        armSkips(!naturalAdvance);
        closeMenus(); // an open pause menu would keep the mission from ending
        if (!naturalAdvance) {
            // Game thread loop (0xA2900) increments levelIndex by +1 when missionCompleted != 0,
            // so clear missionCompleted when selecting an explicit target mission.
            if (g_.missionCompleted) *g_.missionCompleted = 0;
            f_.levelSelect(number);
            sequenceShifted_ = true;
        }
        *g_.endMission = 1;
        return true;
    }

    void showHudMessage(std::string_view text) override {
        if (installed_.empty() || loading_ || *g_.gameMode != 1) return;
        const auto length = std::min<std::size_t>(text.size(), 0x4F);
        std::memcpy(g_.hudText, text.data(), length);
        g_.hudText[length] = '\0';
        *g_.hudExpire = *g_.curTick + 0x480;
        *g_.hudPriority = 0;
        *g_.hudDirty = 1;
    }

    AutomapSnapshot automapState() const override {
        std::scoped_lock lock(automapMutex_);
        return publishedAutomap_;
    }

    void setAutomapForTest(bool open, std::int32_t zoom = 0) override {
        if (!automapReady_ || !exactBuild_) return;
        pendingAutomapZoom_.store(zoom, std::memory_order_release);
        pendingAutomapOpen_.store(open ? 1 : 0, std::memory_order_release);
    }

    // ---- remote players ----------------------------------------------------
    EntityHandle spawnRemote(const RemotePlayerVisual& visual) override {
        if (!canCallEngine()) return 0;
        const auto sprite = pickWax(visual.identity);
        if (sprite < 0) return 0;
        const auto& state = visual.player;
        RSector* sector = findSector(toFx(state.pos), state.sectorId);
        if (!sector) sector = player()->sector;
        if (!sector) return 0;
        SecObject* obj = f_.objectAllocate();
        if (!obj) return 0;
        f_.objectSetWax(obj, playerWax(sprite, visual.identity.color));
        obj->entityFlags = kProxyFlags;
        obj->worldWidth = kPlayerRadius;
        obj->worldHeight = kPlayerHeight;
        obj->pos = toFx(state.pos);
        obj->yaw = static_cast<sdk::angle14_t>(angle(state.yaw));
        obj->pitch = 0;
        obj->frame = 0;
        obj->anim = 0;
        {
            Suppress guard(*this);
            f_.sectorAddObject(sector, obj);
        }
        const EntityHandle handle = ++nextHandle_;
        remotes_[handle] = {obj, state.playerId, static_cast<std::uint8_t>(sprite), state.health, 0, 0,
                            visual.identity, (state.flags & net::Alive) != 0};
        return handle;
    }

    // Whether the viewer (the local player) is in front of the object, within about 80 degrees.
    bool facesViewer(const SecObject* obj) const {
        const SecObject* viewer = player();
        if (!viewer || !viewer->sector || obj == viewer) return true;
        const double dx = double(viewer->pos.x) - obj->pos.x, dz = double(viewer->pos.z) - obj->pos.z;
        const double distance = std::hypot(dx, dz);
        if (distance < kOne) return true;
        const double radians = angle(obj->yaw) * 2 * std::numbers::pi / sdk::kAngleFull;
        return (std::sin(radians) * dx + std::cos(radians) * dz) / distance > 0.17;
    }

    void setNetworkFreeze(bool frozen) override { networkFreeze_.store(frozen, std::memory_order_release); }

    void updateRemote(EntityHandle handle, const RemotePlayerVisual& visual) override {
        const auto found = remotes_.find(handle);
        if (found == remotes_.end() || !canCallEngine()) return;
        Remote& remote = found->second;
        SecObject* obj = remote.obj;
        const auto& state = visual.player;
        const auto now = *g_.curTick;
        const bool alive = (state.flags & net::Alive) != 0;
        if (alive && state.health < remote.health) remote.painUntil = now + 48;
        remote.health = state.health;
        if (remote.identity.color != visual.identity.color || remote.identity.sprite != visual.identity.sprite ||
            remote.identity.character != visual.identity.character) {
            if (const auto sprite = pickWax(visual.identity); sprite >= 0) {
                obj->asset = playerWax(sprite, visual.identity.color);
                remote.sprite = static_cast<std::uint8_t>(sprite);
            }
        }
        remote.identity = visual.identity;
        remote.alive = alive;
        if (alive) remote.diedAt = 0;
        else if (!remote.diedAt) remote.diedAt = now;

        obj->pos = toFx(state.pos);
        obj->yaw = static_cast<sdk::angle14_t>(angle(state.yaw));
        // A corpse must not block movement or shots.
        obj->worldWidth = alive ? kPlayerRadius : 0;
        obj->worldHeight = !alive ? 0 : state.animState == AnimCrouch ? kCrouchHeight : kPlayerHeight;

        // Standard DF actor WAX layout: 0 walk, 1 attack, 3 die, 5 stand, 12 hurt.
        int anim = 5;
        if (!alive) anim = 3;
        else if (now < remote.painUntil) anim = 12;
        else if ((state.flags & net::Firing) || state.animState == AnimShoot) anim = 1;
        else if (state.animState == AnimWalk) anim = 0;
        const sdk::Wax* wax = waxes_[remote.sprite];
        // Attack and hurt sequences have one picture for every viewing angle, so seen from behind
        // they would show the player turned towards the viewer: use the walking or standing pictures.
        if ((anim == 1 || anim == 12) && !waxDirectional(wax, anim) && !facesViewer(obj)) anim = state.animState == AnimWalk ? 0 : 5;
        int frames = waxFrames(wax, anim);
        const bool holdIdleFrame = anim == 5 && frames == 0;
        if (!frames) frames = waxFrames(wax, anim = 0);
        if (frames) {
            const auto step = holdIdleFrame ? 0u : (alive ? now : now - remote.diedAt) / 18; // 8 fps
            obj->anim = anim;
            obj->frame = static_cast<std::int32_t>(alive ? step % frames : std::min<std::uint32_t>(step, frames - 1));
        }

        RSector* sector = findSector(obj->pos, state.sectorId);
        if (sector && sector != obj->sector) {
            Suppress guard(*this);
            f_.sectorAddObject(sector, obj);
        }
    }

    void despawnRemote(EntityHandle handle) override {
        if (!canCallEngine()) {
            if (remotes_.contains(handle)) defer([this, handle] { despawnRemote(handle); });
            return;
        }
        const auto found = remotes_.find(handle);
        if (found == remotes_.end()) return; // freed with an earlier level
        SecObject* obj = found->second.obj;
        const auto id = found->second.playerId;
        if (id < remoteCheckpoints_.size()) remoteCheckpoints_[id].reset();
        remotes_.erase(found);
        Suppress guard(*this);
        f_.objectFree(obj);
    }

    // ---- rules -------------------------------------------------------------
    void setCoopRules(const std::optional<net::Rules>& rules) override {
        rules_ = rules;
        if (!rules_) {
            events_.clear();
            pending_.clear();
            targets_.clear();
        }
    }

    // Generator state is reconciled on the next game tick.
    void setLocalAiEnabled(bool enabled) override { aiEnabled_ = enabled; }

    // ---- world -------------------------------------------------------------
    void applyInf(const InfEvent& event) override {
        if (!canCallEngine()) {
            defer([this, event] { applyInf(event); });
            return;
        }
        RSector* sector = sectorAt(event.sectorId);
        if (!sector) return;
        // Pass the sender's proxy as a "player" so entity masks and teleports act on it.
        SecObject* entity = proxyFor(event.senderId);
        const auto flags = entity ? entity->entityFlags : 0;
        if (entity) entity->entityFlags = sdk::EntityFlag::kPlayer;
        {
            Suppress guard(*this);
            const auto mask = static_cast<std::uint32_t>(event.param);
            if (event.eventType == 0) {
                f_.sectorSendMessage(sector, event.msgType, entity, mask);
            } else if (event.eventType == 1 && sector->walls && event.wallId >= 0 && event.wallId < sector->wallCount) {
                f_.wallSendMessage(&sector->walls[event.wallId], event.msgType, entity, mask);
            }
        }
        if (entity) entity->entityFlags = flags;
    }

    std::vector<net::ElevatorState> sampleElevators() const override {
        std::vector<net::ElevatorState> result;
        if (!levelReady()) return result;
        forEachElement<sdk::InfElevator>(*g_.elevators, [&](sdk::InfElevator* e) {
            const auto id = elevatorIds_.find(e);
            if (id == elevatorIds_.end() || !e->value) return;
            const auto state = static_cast<std::uint8_t>((e->flags & 3) | (stopIndex(e) << 2));
            result.push_back({id->second, *e->value, state});
        });
        return result;
    }

    void applyElevators(std::span<const net::ElevatorState> states) override {
        if (!canCallEngine()) return; // the host resends continuously
        std::unordered_map<std::int32_t, sdk::InfElevator*> live;
        forEachElement<sdk::InfElevator>(*g_.elevators, [&](sdk::InfElevator* e) {
            if (const auto id = elevatorIds_.find(e); id != elevatorIds_.end()) live[id->second] = e;
        });
        const auto now = *g_.curTick;
        for (const auto& state : states) {
            const auto found = live.find(state.id);
            if (found == live.end() || !found->second->value) continue;
            sdk::InfElevator* e = found->second;
            const bool moving = state.state & sdk::ElevFlag::kMoving;
            const int stop = state.state >> 2;
            const auto drift = std::abs(std::int64_t(*e->value) - state.height);
            const bool differs = ((e->flags ^ state.state) & 3) || stopIndex(e) != stop ||
                                 drift > (moving ? 4 * kOne : kOne / 2);
            if (!differs) {
                elevatorDrift_.erase(state.id);
                continue;
            }
            // Give a local activation time to reach the host before overriding it.
            const auto since = elevatorDrift_.try_emplace(state.id, now).first->second;
            if (now - since < 36) continue;
            elevatorDrift_.erase(state.id);

            Suppress guard(*this);
            if (drift > (moving ? 4 * kOne : kOne / 2)) {
                // Move through the engine so walls and riders follow: a zero-speed
                // temporary stop is how ElevatorGotoStop snaps as well.
                sdk::InfStop target{};
                target.value = state.height;
                const auto speed = e->speed;
                const auto accel = e->_x1C;
                auto* next = e->nextStop;
                e->speed = 0;
                e->_x1C = 0;
                e->nextStop = &target;
                f_.elevatorUpdatePosition(e);
                e->speed = speed;
                e->_x1C = accel;
                e->nextStop = next;
            }
            setStop(e, stop);
            e->flags = static_cast<std::uint8_t>((e->flags & ~sdk::ElevFlag::kEnabled) |
                                                 (state.state & sdk::ElevFlag::kEnabled));
            if (moving) {
                f_.elevatorStartMoving(e);
            } else {
                e->flags &= static_cast<std::uint8_t>(~sdk::ElevFlag::kMoving);
                e->nextTick = 0xFFFFFFFFu; // hold until the host moves it
            }
        }
    }

    void applyItem(const net::ItemKeyGoalEvent& event, bool, bool localRecipient) override {
        if (!canCallEngine()) {
            defer([this, event, localRecipient] { applyItem(event, false, localRecipient); });
            return;
        }
        if (event.kind == net::ItemKind::Key) {
            if (!localRecipient) return;
            if (auto* byte = keyByte(event.id)) *byte = 1;
            showHudMessage(tr(Text::KeyFound));
        } else if (event.kind == net::ItemKind::Goal) {
            if (event.id < 0 || event.id >= 20 || g_.goals[event.id]) return;
            const int group = event.id / 10, index = event.id % 10;
            Suppress guard(*this);
            f_.missionGoalComplete(nullptr, group, index);
            // Item goals also advance the level's "complete" sector (see ItemTask).
            if (group == 1 && collectObjective(index) && *g_.completeSector) {
                f_.sectorSendMessage(*g_.completeSector, sdk::Msg::kTrigger, nullptr, 0);
            }
            showHudMessage(tr(Text::ObjectiveComplete));
        }
        // Weapon stay is resolved locally in the pickup hook; nothing to apply here.
    }

    // ---- enemies -----------------------------------------------------------
    std::vector<EnemyState> sampleEnemies() const override {
        std::vector<EnemyState> result;
        if (!levelReady()) return result;
        result.reserve(enemies_.size());
        for (std::uint32_t id = 0; id < enemies_.size(); ++id) {
            const Enemy& enemy = enemies_[id];
            EnemyState state;
            state.enemyNetId = id;
            state.pos = enemy.lastPos;
            state.sectorId = enemy.lastSector;
            if (const SecObject* obj = enemy.obj) {
                state.pos = toNet(obj->pos);
                state.yaw = angle(obj->yaw);
                state.sectorId = sectorIndex(obj->sector);
                state.animState = static_cast<std::uint8_t>(std::clamp(obj->anim, 0, 31));
                state.frame = static_cast<std::uint8_t>(std::clamp(obj->frame, 0, 31));
                const auto* damage = damageModule(enemy.actor);
                state.hp = damage ? wholeUnits(damage->hitPoints) : enemy.killed ? 0 : 1;
                state.flags = state.hp ? 1 : 0;
            }
            result.push_back(state);
        }
        return result;
    }

    void applyEnemySnapshot(std::span<const EnemyState> states) override {
        if (!canCallEngine()) return;
        for (const auto& state : states) {
            if (state.enemyNetId >= enemies_.size()) continue;
            Enemy& enemy = enemies_[state.enemyNetId];
            if (!enemy.obj || enemy.killed) continue;
            if (state.hp == 0) {
                // Snap to the host's final position before triggering death so corpses/wreckage
                // (e.g. dedmouse.fme) spawn at the exact same spot as on the host.
                enemy.obj->pos = toFx(state.pos);
                if (RSector* sector = sectorAt(state.sectorId); sector && sector != enemy.obj->sector) {
                    Suppress guard(*this);
                    f_.sectorAddObject(sector, enemy.obj);
                }
                killEnemy(enemy);
                continue;
            }
            SecObject* obj = enemy.obj;
            if (enemy.actor) enemy.actor->velocity = {0, 0, 0};
            obj->pos = toFx(state.pos);
            obj->yaw = static_cast<sdk::angle14_t>(angle(state.yaw));
            if (obj->type == sdk::ObjType::Sprite && state.frame < waxFrames(static_cast<sdk::Wax*>(obj->asset), state.animState)) {
                obj->anim = state.animState;
                obj->frame = state.frame;
            }
            RSector* sector = sectorAt(state.sectorId);
            if (sector && sector != obj->sector) {
                Suppress guard(*this);
                f_.sectorAddObject(sector, obj);
            }
        }
    }

    void redirectEnemyTargets(std::span<const EnemyTargetAssignment> targets) override {
        targets_.assign(enemies_.size(), 0);
        for (const auto& assignment : targets) {
            if (assignment.enemyNetId < targets_.size()) targets_[assignment.enemyNetId] = assignment.target.handle;
        }
    }

    std::optional<net::EnemyDamageEvent> damageEnemy(const net::EnemyDamageEvent& request) override {
        if (!canCallEngine()) {
            // Applied late; the next enemy snapshot carries the result to clients.
            defer([this, request] { damageEnemy(request); });
            return std::nullopt;
        }
        if (request.enemyNetId >= enemies_.size()) return std::nullopt;
        Enemy& enemy = enemies_[request.enemyNetId];
        if (!enemy.obj || enemy.killed) return std::nullopt;
        {
            Suppress guard(*this);
            // 0x17 reads damage and force from the message args; zero force means the
            // explosion position only needs to be sane.
            *g_.msgArg1 = std::int32_t(std::min<std::uint16_t>(request.damage, 1000)) << 16;
            *g_.msgArg2 = 0;
            if (g_.explosionPos) *g_.explosionPos = enemy.obj->pos;
            f_.objectSendMessage(enemy.obj, sdk::Msg::kExplosion, enemyHandler(enemy));
        }
        auto result = request;
        const auto* damage = damageModule(enemy.actor);
        result.killed = damage && damage->hitPoints <= 0;
        return result;
    }

    void applyEnemyDamageResult(const net::EnemyDamageEvent& result) override {
        if (!result.killed) return;
        if (!canCallEngine()) {
            defer([this, result] { applyEnemyDamageResult(result); });
            return;
        }
        if (result.enemyNetId >= enemies_.size()) return;
        Enemy& enemy = enemies_[result.enemyNetId];
        if (enemy.obj && !enemy.killed) killEnemy(enemy);
    }

    // ---- projectiles -------------------------------------------------------
    void spawnProjectile(const ProjectileDesc& desc) override {
        if (!canCallEngine() || desc.projType == 0 || desc.projType >= kProjectileTypes) return;
        const auto pos = toFx(desc.pos);
        RSector* sector = findSector(pos, -1);
        if (!sector) return;
        SecObject* source = proxyFor(desc.ownerId);
        int owner = desc.ownerId;
        // The host also forwards enemy shots under its own id: they start far from it.
        if (desc.ownerId == net::kHostId && (!source || distance(source->pos, pos) > 10 * kOne)) {
            if (SecObject* shooter = nearestEnemy(pos, 12 * kOne)) {
                source = shooter;
                owner = kOwnerEnemy;
            }
        }
        Suppress guard(*this);
        auto* proj = f_.projectileCreate(desc.projType, sector, pos.x, pos.y, pos.z, source);
        if (!proj || !proj->logic.obj) return;
        proj->excludeObj = source;
        const double x = desc.dir.x, y = desc.dir.y, z = desc.dir.z;
        const double length = std::sqrt(x * x + y * y + z * z);
        if (length > 0 && desc.speed > 0) {
            constexpr double kToAngle = double(sdk::kAngleFull) / (2 * std::numbers::pi);
            const auto yaw = static_cast<std::int16_t>(std::lround(std::atan2(x, z) * kToAngle));
            const auto pitch = static_cast<std::int16_t>(std::lround(std::asin(std::clamp(-y / length, -1.0, 1.0)) * kToAngle));
            const auto speed = proj->speed;
            proj->speed = desc.speed;
            f_.projectileSetDirection(proj, pitch, yaw);
            proj->speed = speed;
        }
        // Clients only draw it. The host keeps damage so teammate hits register there.
        if (client()) proj->damage = 0;
        owners_[proj->logic.obj] = owner;
    }

    void spawnExplosion(const net::ExplosionEvent& explosion) override {
        if (!canCallEngine() || explosion.expType >= kEffectTypes) return;
        const auto pos = toFx(explosion.pos);
        RSector* sector = findSector(pos, explosion.sectorId);
        if (!sector) return;
        rememberEffect(pos.x, pos.z, explosion.ownerId);
        Suppress guard(*this);
        f_.effectSpawn(explosion.expType, sector, pos.x, pos.y, pos.z, proxyFor(explosion.ownerId));
    }

    // ---- combat and respawn ------------------------------------------------
    void applyPlayerCombat(const net::PlayerCombatEvent& event) override {
        if (!canCallEngine()) {
            defer([this, event] { applyPlayerCombat(event); });
            return;
        }
        if (!event.damage || *g_.playerDead) return;
        if (event.attackerId < net::kMaxPlayers && (!rules_ || !rules_->friendlyFire)) return;
        Suppress guard(*this);
        f_.playerApplyDamage(0, std::int32_t(std::min<std::uint16_t>(event.damage, 1000)) << 16, true);
    }

    std::optional<RespawnLocation> chooseRespawn(std::uint8_t playerId) const override {
        if (!levelReady()) return std::nullopt;
        // Only the host picks respawn places, so its own player is the local one.
        const bool local = playerId == net::kHostId;
        if (playerId < remoteCheckpoints_.size())
            if (const auto ledge = pitRespawn(local ? player() : proxyFor(playerId),
                                              local ? localCheckpoint_ : remoteCheckpoints_[playerId])) {
                Logger::instance().write(LogLevel::info, "Pit death: respawning at the checkpoint in sector " +
                                                             std::to_string(ledge->sectorId));
                return ledge;
            }
        const SecObject* mate{};
        // A live teammate can already be falling. Never spawn another player in the pit.
        const auto safeMate = [](const SecObject* obj) {
            return obj && obj->sector && !(obj->sector->flags2 & kSectorDeathPit);
        };
        if (!local && !*g_.playerDead && safeMate(player())) mate = player();
        for (const auto& [handle, remote] : remotes_) {
            if (!mate && remote.playerId != playerId && remote.alive && safeMate(remote.obj)) mate = remote.obj;
        }
        if (mate) {
            // Step behind the teammate so the two bodies do not overlap.
            auto pos = mate->pos;
            const double radians = angle(mate->yaw) * 2 * std::numbers::pi / sdk::kAngleFull;
            const auto x = pos.x - static_cast<fixed16_16>(std::sin(radians) * 4 * kOne);
            const auto z = pos.z - static_cast<fixed16_16>(std::cos(radians) * 4 * kOne);
            if (f_.sectorPointInside(mate->sector, x, z)) {
                pos.x = x;
                pos.z = z;
            }
            return RespawnLocation{toNet(pos), sectorIndex(mate->sector)};
        }
        if (startSector_ < 0) return std::nullopt;
        return RespawnLocation{toNet(startPos_), startSector_};
    }

    void respawnLocal(const RespawnLocation& location) override {
        if (!canCallEngine()) {
            defer([this, location] { respawnLocal(location); });
            return;
        }
        if (!*g_.playerDead) return;
        // The host sees an interpolated proxy which can miss a ledge or lag behind a fall.
        // Keep host timing, but prefer the client's own recorded ledge for a local pit death.
        const auto ledge = client() ? pitRespawn(player(), localCheckpoint_) : std::nullopt;
        const auto& target = ledge ? *ledge : location;
        auto pos = toFx(target.pos);
        RSector* sector = findSector(pos, target.sectorId);
        if (!sector) {
            sector = sectorAt(startSector_);
            pos = startPos_;
        }
        if (!sector) return;
        Suppress guard(*this);
        revive();
        f_.playerResetMotion();
        SecObject* obj = player();
        applyCheckpointSpot(sector, pos, obj, "Checkpoint respawn");
        obj->pos = pos;
        *g_.playerYPos = pos.y;
        f_.playerSetSector(sector);
        *g_.invulnUntilTick = *g_.curTick + 0x1B0;
        f_.weaponSetImmediate(*g_.curWeapon);
        showHudMessage(tr(Text::Respawned));
    }

private:
    // A checkpoint sector states where its players come back facing: with a native SAFE spot
    // inside it (which also places them), or else with the yaw in its flags.
    void applyCheckpointSpot(RSector* sector, sdk::Vec3Fx& pos, SecObject* obj, const char* what) const {
        if (!sector || !(sector->flags2 & kSectorCheckpoint)) return;
        auto yaw = checkpointYaw(sector->flags2);
        if (f_.findSafeSpot) {
            if (const sdk::SafeSpot* safe = f_.findSafeSpot(sector); safe && safe->sector == sector) {
                if (f_.sectorPointInside(sector, safe->x, safe->z)) {
                    pos.x = safe->x;
                    pos.z = safe->z;
                }
                yaw = safe->yaw;
            }
        }
        if (!yaw) return;
        pos.y = standHeight(*sector);
        *g_.playerYaw = *yaw;
        *g_.playerPitch = 0;
        if (obj) obj->yaw = *yaw;
        if (g_.info) g_.info->yaw = *yaw;
        const auto deg = ((*yaw & 0x3FFF) * 360 + sdk::kAngleFull / 2) / sdk::kAngleFull % 360;
        Logger::instance().write(LogLevel::info, std::string(what) + ": sector " + std::to_string(sectorIndex(sector)) +
                                                     " pos=(" + std::to_string(pos.x / double(kOne)) + "," +
                                                     std::to_string(pos.z / double(kOne)) + ") yaw_deg=" + std::to_string(deg));
    }

    // Where somebody stands in this sector: on its walkway, if it has one above the floor.
    static fixed16_16 standHeight(const RSector& sector) {
        return sector.floorHeight + std::min<fixed16_16>(sector.secondHeight, 0);
    }

    // A player who died in a marked pit goes back to their own last checkpoint.
    static std::optional<RespawnLocation> pitRespawn(const SecObject* victim,
                                                     const std::optional<RespawnLocation>& checkpoint) {
        if (!victim || !victim->sector || !(victim->sector->flags2 & kSectorDeathPit)) return std::nullopt;
        return checkpoint;
    }

    void trackCheckpoints() {
        const auto visit = [this](const SecObject* obj, std::optional<RespawnLocation>& checkpoint) {
            if (!obj || !obj->sector || !(obj->sector->flags2 & kSectorCheckpoint)) return;
            // A proxy can retain its previous sector when a position lookup fails.
            if (!f_.sectorPointInside(obj->sector, obj->pos.x, obj->pos.z)) return;
            auto pos = obj->pos;
            pos.y = standHeight(*obj->sector);
            checkpoint = RespawnLocation{toNet(pos), sectorIndex(obj->sector)};
        };
        if (!*g_.playerDead) visit(player(), localCheckpoint_);
        for (const auto& [handle, remote] : remotes_)
            if (remote.alive && remote.playerId < remoteCheckpoints_.size())
                visit(remote.obj, remoteCheckpoints_[remote.playerId]);
    }

    // The brain module of a generic actor keeps its own walking speed (16.16) at +0x44 and
    // +0x48; a gamorrean guard starts with 12 and 10. The layout is checked before writing.
    static void quickenBoss(sdk::ActorDispatch& actor) {
        for (auto* module : actor.modules) {
            if (!module) continue;
            auto* words = reinterpret_cast<std::int32_t*>(module);
            auto& walk = words[0x44 / 4];
            auto& other = words[0x48 / 4];
            if (walk != (12 << 16) || other != (10 << 16)) continue;
            walk *= 2;
            other *= 2;
            Logger::instance().write(LogLevel::info, "Boss walking speed raised");
        }
    }

    // Can something `height` tall walk through this wall into the next sector?
    static bool passable(const RWall& wall, fixed16_16 height) {
        constexpr std::uint32_t kSolid = 2u | 4u; // always solid, or only the player may cross
        const RSector* from = wall.sector;
        const RSector* to = wall.nextSector;
        if (!from || !to || (wall.flags3 & kSolid)) return false;
        const auto floor = std::min(from->floorHeight, to->floorHeight); // Y points down
        const auto ceiling = std::max(from->ceilingHeight, to->ceilingHeight);
        return floor - ceiling >= height &&
               std::abs(std::int64_t(from->floorHeight) - to->floorHeight) <= (4 << 16);
    }

    // Doorways from one sector to another, in walking order; empty if there is no way.
    std::vector<const RWall*> route(const RSector* start, const RSector* goal, fixed16_16 height) const {
        std::vector<const RWall*> doors;
        if (!start || !goal || start == goal) return doors;
        std::unordered_map<const RSector*, const RWall*> cameBy{{start, nullptr}};
        std::vector<const RSector*> queue{start};
        for (std::size_t head = 0; head < queue.size() && !cameBy.contains(goal); ++head) {
            const RSector* sector = queue[head];
            for (std::int32_t i = 0; i < sector->wallCount; ++i) {
                const RWall& wall = sector->walls[i];
                if (!passable(wall, height) ||
                    !cameBy.try_emplace(wall.nextSector, &wall).second) continue;
                queue.push_back(wall.nextSector);
            }
        }
        for (const RSector* at = goal; at != start;) {
            const auto found = cameBy.find(at);
            if (found == cameBy.end()) return {};
            doors.push_back(found->second);
            at = found->second->sector;
        }
        std::reverse(doors.begin(), doors.end());
        return doors;
    }

    static sdk::Vec2Fx middle(const RWall& wall) {
        return {wall.w0->x / 2 + wall.w1->x / 2, wall.w0->z / 2 + wall.w1->z / 2};
    }

    // Native AI can turn around at a narrow bend even with a fresh lastSeenPlayer.
    // Guide long pursuits portal by portal, releasing control for close combat.
    void pursue(Enemy& enemy, const SecObject& prey, double distance) {
        auto* boss = enemy.obj;
        const auto now = std::chrono::steady_clock::now();
        const double seconds = std::clamp(std::chrono::duration<double>(now - enemy.lastStep).count(), 0.0, 0.05);
        enemy.lastStep = now;
        enemy.actor->flags &= ~1u;
        enemy.actor->lastSeenPlayer = {prey.pos.x, prey.pos.z};
        if (!boss->sector || distance < 18.0 * 65536) {
            enemy.stepSector = nullptr;
            return;
        }
        if (!enemy.stepSector) {
            enemy.stepSector = boss->sector;
            enemy.step = boss->pos;
            enemy.nextRoute = {};
        }
        if (now >= enemy.nextRoute) {
            const auto doors = route(enemy.stepSector, prey.sector, boss->worldHeight);
            enemy.door = doors.empty() ? nullptr : doors.front();
            enemy.nextRoute = now + std::chrono::milliseconds(200);
        }
        const auto* door = enemy.door;
        if ((!door && enemy.stepSector != prey.sector) || (door && !passable(*door, boss->worldHeight))) {
            enemy.stepSector = nullptr;
            return;
        }
        const auto target = door ? middle(*door) : sdk::Vec2Fx{prey.pos.x, prey.pos.z};
        enemy.actor->lastSeenPlayer = target;
        const double dx = double(target.x) - enemy.step.x, dz = double(target.z) - enemy.step.z;
        const double left = std::hypot(dx, dz), stride = 24.0 * 65536 * seconds;
        if (left <= stride) {
            enemy.step.x = target.x;
            enemy.step.z = target.z;
            if (door) enemy.stepSector = door->nextSector;
            enemy.nextRoute = {};
        } else {
            enemy.step.x += static_cast<fixed16_16>(dx / left * stride);
            enemy.step.z += static_cast<fixed16_16>(dz / left * stride);
            // Never cut through a solid corner in a concave sector.
            if (!f_.sectorPointInside(enemy.stepSector, enemy.step.x, enemy.step.z)) {
                enemy.stepSector = nullptr;
                return;
            }
        }
        enemy.step.y = enemy.stepSector->floorHeight;
        Suppress guard(*this);
        boss->pos = enemy.step;
        if (left > 65536.0) boss->yaw = static_cast<sdk::angle14_t>(std::atan2(dx, dz) / (2 * std::numbers::pi) * sdk::kAngleFull);
        if (boss->sector != enemy.stepSector) f_.sectorAddObject(enemy.stepSector, boss);
    }

    // Visit tagged sectors on both peers. Leave ownership with the engine.
    void fadeCorpses() {
        const auto now = std::chrono::steady_clock::now();
        if (corpseSectors_.empty() || now < nextCorpseScan_) return;
        nextCorpseScan_ = now + std::chrono::milliseconds(250);
        int hidden = 0;
        for (auto* sector : corpseSectors_) {
            if (!sector->objectList) continue;
            for (int i = 0; i < sector->objectCapacity; ++i) {
                auto* obj = sector->objectList[i];
                if (!obj || obj->type != sdk::ObjType::Sprite ||
                    !(obj->entityFlags & sdk::EntityFlag::kCorpse)) continue;
                const auto first = corpseTimes_.try_emplace(obj, now).first;
                if (now - first->second < std::chrono::seconds(3)) continue;
                obj->type = sdk::ObjType::Spirit;
                corpseTimes_.erase(first);
                ++hidden;
            }
        }
        if (hidden) Logger::instance().write(LogLevel::info, "Hangar corpses hidden: " + std::to_string(hidden));
    }

    // KEX draws a distant 3DO that straddles the screen edge as a streak that runs up to
    // the top of the screen (Hoth's mountain slopes, from 650 units on). Maps mark the
    // sectors of such meshes; each mesh is drawn only while its whole footprint is in view
    // or it is close. The meshes are narrow, so only a sliver at the edge goes missing.
    void cullFarMeshes() {
        const SecObject* eye = player();
        if ((farMeshes_.empty() && offscreen_.empty()) || !eye) return;
        RECT rc{};
        double aspect = 16.0 / 9.0;
        if (HWND hwnd = GetActiveWindow(); hwnd && GetClientRect(hwnd, &rc) && rc.bottom > 0)
            aspect = double(rc.right) / rc.bottom;
        // KEX keeps the 4:3 vertical field of view and widens the horizontal one.
        // Measured in game: 2 degrees past this edge the streaks come back, 0 is clean.
        const double limit = std::atan(0.75 * aspect) - 1.0 * std::numbers::pi / 180;
        const double yaw = angle(*g_.playerYaw) * 2 * std::numbers::pi / sdk::kAngleFull;
        const double fx = std::sin(yaw), fz = std::cos(yaw);
        const double ex = eye->pos.x / 65536.0, ez = eye->pos.z / 65536.0;
        // Each far mesh is a bounding circle around its origin.
        // With the 64-bit frustum clipper active, distant 3DOs no longer streak at the
        // screen edge, so hide a mesh only when its entire sphere is outside the view.
        // Beyond kMeshHideRange a mesh is not drawn at all (frame time; the sky painting
        // carries the far skyline), with some hysteresis so it does not flicker. Each mesh
        // goes on its own distance: the ridge pieces are whole slices of the slope, so the
        // nearest part of a range appears first instead of the whole range at once. (Merged
        // into one group, the south cliff and its 18 lintel copies were all drawn whenever
        // any piece was within range: about 2 ms a frame from the far end of the trench.)
        const auto show = [](FarMesh& mesh, bool hide) {
            if (hide == mesh.hidden) return;
            mesh.hidden = hide;
            mesh.obj->type = hide ? sdk::ObjType::Spirit : sdk::ObjType::Model3D;
        };
        for (auto& mesh : farMeshes_) {
            const double dx = mesh.obj->pos.x / 65536.0 - ex, dz = mesh.obj->pos.z / 65536.0 - ez;
            const double range = std::hypot(dx, dz);
            const double off = std::abs(std::atan2(dx * fz - dz * fx, dx * fx + dz * fz));
            // Ridge pieces are slices of the slope about kRidgeReach from their origin on the
            // ground; their 3D radius grows with the height of the peak, and with it the tall
            // pieces popped in ahead of their neighbours as lone spires.
            // A lifted mesh homed in a walkable sector is a rock copy that fills the screen
            // window of the ground in front of the cliff openings: only needed up close. The
            // copies homed in the ridges carry the rock from further away. Its lift is its
            // footprint radius (the engine reports about 255 for these meshes).
            const bool filler = !mesh.grouped && mesh.lift > kCopyLift;
            const double nearest = range - (mesh.grouped ? kRidgeReach : filler ? mesh.lift : mesh.radius);
            const double cutoff = filler ? (mesh.beyond ? kCopyShowRange : kCopyHideRange)
                                         : (mesh.beyond ? kMeshShowRange : kMeshHideRange);
            mesh.beyond = nearest > cutoff;
            bool hide = mesh.beyond;
            if (clip3dReady_) {
                // The 64-bit clipper draws edge-crossing meshes cleanly: cull only what
                // lies wholly outside the view.
                const bool outside = range > mesh.radius && off - std::asin(mesh.radius / range) > limit + 0.12;
                hide = hide || outside;
            } else {
                const bool whole = range > mesh.radius && off + std::asin(mesh.radius / range) <= limit;
                hide = hide || (range + mesh.radius > 250 && nearest > 150 && !whole);
            }
            show(mesh, hide);
        }
        // Walkers, ships, and hangar props: skip while no part of their bounding sphere is in view.
        for (auto& prop : offscreen_) {
            const double dx = prop.obj->pos.x / 65536.0 - ex, dz = prop.obj->pos.z / 65536.0 - ez;
            const double range = std::hypot(dx, dz);
            const double off = std::abs(std::atan2(dx * fz - dz * fx, dx * fx + dz * fz));
            const bool hide = range > prop.radius && off - std::asin(prop.radius / range) > limit + 0.08;
            if (hide == prop.hidden) continue;
            prop.hidden = hide;
            prop.obj->type = hide ? sdk::ObjType::Spirit : sdk::ObjType::Model3D;
        }
    }

    // Hoth wave two starts in western bays with a clear eastbound lane.
    // Keep each soldier in its own row until it clears the shutter, then allow
    // normal combat movement instead of holding a firing position inside.
    void deploy(Enemy& enemy, const SecObject& prey) {
        const auto now = std::chrono::steady_clock::now();
        auto* obj = enemy.obj;
        if (!enemy.deployed) {
            auto* sector = enemy.stepSector;
            if (!sector) return;
            if (!enemy.door) {
                for (int i = 0; i < sector->wallCount; ++i) {
                    const auto& wall = sector->walls[i];
                    if (wall.nextSector && passable(wall, obj->worldHeight)) {
                        enemy.door = &wall;
                        enemy.lastStep = now;
                        break;
                    }
                }
                if (!enemy.door) return;
            }
            const double dt = std::clamp(std::chrono::duration<double>(now - enemy.lastStep).count(), 0.0, 0.05);
            enemy.lastStep = now;
            auto next = enemy.step;
            next.x += static_cast<fixed16_16>(dt * 16.0 * 65536);
            if (!f_.sectorPointInside(sector, next.x, next.z)) {
                RSector* adjacent = nullptr;
                for (int i = 0; i < sector->wallCount; ++i) {
                    const auto& wall = sector->walls[i];
                    if (passable(wall, obj->worldHeight) && f_.sectorPointInside(wall.nextSector, next.x, next.z)) {
                        adjacent = wall.nextSector;
                        break;
                    }
                }
                if (!adjacent) return;
                enemy.stepSector = adjacent;
            }
            enemy.step = next;
            Suppress guard(*this);
            obj->pos = next;
            if (obj->sector != enemy.stepSector) f_.sectorAddObject(enemy.stepSector, obj);
            if (next.x < middle(*enemy.door).x + (24 << 16)) {
                enemy.actor->lastSeenPlayer = {next.x + (30 << 16), next.z};
                enemy.actor->flags &= ~1u;
                return;
            }
            enemy.deployed = true;
            Logger::instance().write(LogLevel::info, "Wave 2 entered hangar");
        }
        if (now < enemy.nextRoute) return;
        enemy.nextRoute = now + std::chrono::milliseconds(250);
        enemy.actor->flags &= ~1u;
        enemy.actor->lastSeenPlayer = {prey.pos.x, prey.pos.z};
    }

    // The hurt sequence (12) of the boss is a single picture, so every hit froze its walk
    // while it kept moving. That picture is repointed at the current walk frame of the same
    // angle: the engine keeps its own hurt state and the screen shows walking. Every peer.
    void walkThroughPain() {
        for (const Enemy& enemy : enemies_) {
            const SecObject* obj = enemy.obj;
            if (!enemy.lair || enemy.killed || !obj || obj->type != sdk::ObjType::Sprite || !obj->asset) continue;
            auto* base = static_cast<std::byte*>(obj->asset);
            const auto* wax = reinterpret_cast<const sdk::Wax*>(base);
            const int frames = waxFrames(wax, 0);
            if (!frames || !waxFrames(wax, 12)) continue;
            const auto* walk = reinterpret_cast<const sdk::WaxAnim*>(base + wax->animOffsets[0]);
            const auto* pain = reinterpret_cast<const sdk::WaxAnim*>(base + wax->animOffsets[12]);
            const auto rate = static_cast<std::uint32_t>(std::clamp(walk->frameRate, 1, 30));
            const auto step = *g_.curTick * rate / 145 % frames;
            for (int angle = 0; angle < 32; ++angle) {
                const auto* from = reinterpret_cast<const sdk::WaxView*>(base + walk->viewOffsets[angle]);
                auto* to = reinterpret_cast<sdk::WaxView*>(base + pain->viewOffsets[angle]);
                to->frameOffsets[0] = from->frameOffsets[step];
            }
        }
    }

    void driveHunters() {
        for (Enemy& enemy : enemies_) {
            if ((!enemy.boss && !enemy.reinforcement) || !enemy.obj || !enemy.actor || enemy.killed) continue;
            // Blaster hits add to this velocity and used to slide the boss across the room.
            if (enemy.boss) {
                enemy.actor->velocity.x = 0;
                enemy.actor->velocity.z = 0;
            }
            SecObject* boss = enemy.obj;
            const SecObject* prey = nullptr;
            double nearest = 0;
            const auto consider = [&](const SecObject* who) {
                if (!who || !who->sector) return;
                const double range = std::hypot(double(who->pos.x) - boss->pos.x, double(who->pos.z) - boss->pos.z);
                if (!prey || range < nearest) prey = who, nearest = range;
            };
            if (!*g_.playerDead) consider(player());
            for (const auto& [handle, remote] : remotes_)
                if (remote.alive) consider(remote.obj);
            const auto* damage = damageModule(enemy.actor);
            if (!damage || damage->hitPoints <= 0) continue;
            if (enemy.reinforcement) {
                if (prey) deploy(enemy, *prey);
                continue;
            }
            if (!(enemy.actor->flags & 1u) || damage->hitPoints < enemy.startHp ||
                (prey && nearest < 65.0 * 65536)) enemy.hunting = true;
            if (prey && enemy.hunting) pursue(enemy, *prey, nearest);
            else enemy.stepSector = nullptr;
        }
    }

    // Custom maps can require a whole room to be cleared. The engine only reports boss
    // deaths, so the host watches the marked enemies and advances the gate elevator once.
    // Flying droids climb as high as the ceiling lets them, and under an open sky that is out
    // of sight and out of the fight. Keep them near the floor of the sector they are over.
    void capFlyers() {
        for (Enemy& enemy : enemies_) {
            if (!enemy.obj || !enemy.actor || enemy.killed || !enemy.obj->sector) continue;
            const RSector& sector = *enemy.obj->sector;
            if (!(sector.flags1 & kSectorOpenSky)) continue;
            const auto top = sector.floorHeight - (kMaxFlight << 16); // Y points down
            if (enemy.obj->pos.y >= top) continue;
            enemy.obj->pos.y = top;
            if (enemy.actor->velocity.y < 0) enemy.actor->velocity.y = 0;
        }
    }

    void checkClearGate() {
        for (std::size_t group = 0; group < clearGates_.size(); ++group) {
            if (!clearGates_[group]) continue;
            const bool alive = std::any_of(enemies_.begin(), enemies_.end(), [&](const Enemy& enemy) {
                if (!enemy.mustClear || enemy.group != group || !enemy.obj || enemy.killed) return false;
                const auto* damage = damageModule(enemy.actor);
                return !damage || damage->hitPoints > 0;
            });
            if (alive) continue;
            Suppress guard(*this);
            f_.sectorSendMessage(std::exchange(clearGates_[group], nullptr), sdk::Msg::kTrigger, nullptr, 0);
            Logger::instance().write(LogLevel::info, "Marked enemies cleared: gate advanced (group " + std::to_string(group) + ")");
        }
    }

    // Suppresses capture while the bridge itself drives the engine.
    struct Suppress {
        explicit Suppress(EngineBridge& b) : bridge(b) { ++bridge.suppress_; }
        ~Suppress() { --bridge.suppress_; }
        Suppress(const Suppress&) = delete;
        EngineBridge& bridge;
    };

    // Makes AI code see a remote player as "the player" for one non-yielding call.
    struct TargetSwap {
        TargetSwap(EngineBridge& b, SecObject* actor) : bridge(b) {
            if (bridge.swappedPlayer_ || !bridge.host() || !bridge.levelReady()) return;
            const auto enemy = bridge.enemyByObject_.find(actor);
            if (enemy == bridge.enemyByObject_.end() || enemy->second >= bridge.targets_.size()) return;
            const auto remote = bridge.remotes_.find(bridge.targets_[enemy->second]);
            if (remote == bridge.remotes_.end()) return;
            SecObject* proxy = remote->second.obj;
            if (!proxy->worldWidth || !proxy->sector) return;
            bridge.swappedTarget_ = proxy;
            bridge.swappedId_ = remote->second.playerId;
            bridge.applySwap();
            active = true;
        }
        ~TargetSwap() { if (active) bridge.restoreSwap(); }
        TargetSwap(const TargetSwap&) = delete;

        EngineBridge& bridge;
        bool active{};
    };

    // ---- small helpers -----------------------------------------------------
    void applySwap() {
        savedEye_ = {*g_.eyeX, *g_.eyeY, *g_.eyeZ};
        savedDead_ = *g_.playerDead;
        swappedPlayer_ = *g_.playerObject;
        *g_.playerObject = swappedTarget_;
        *g_.eyeX = swappedTarget_->pos.x;
        *g_.eyeY = swappedTarget_->pos.y - kPlayerHeight;
        *g_.eyeZ = swappedTarget_->pos.z;
        *g_.playerDead = 0;
    }
    void restoreSwap() {
        if (!swappedPlayer_) return;
        *g_.playerObject = std::exchange(swappedPlayer_, nullptr);
        *g_.eyeX = savedEye_.x;
        *g_.eyeY = savedEye_.y;
        *g_.eyeZ = savedEye_.z;
        *g_.playerDead = savedDead_;
    }
    SecObject* player() const { return swappedPlayer_ ? swappedPlayer_ : *g_.playerObject; }
    bool levelReady() const {
        return !installed_.empty() && !loading_ && tablesBuilt_ && *g_.gameMode == 1 && player() &&
               *g_.sectors && *g_.sectorCount > 0;
    }
    bool canCallEngine() const { return gameThread_ == GetCurrentThreadId() && levelReady(); }
    bool inSession() const { return rules_.has_value(); }
    bool host() const { return inSession() && aiEnabled_; }
    bool client() const { return inSession() && !aiEnabled_; }
    bool capturing() const { return inSession() && !suppress_ && levelReady(); }

    void defer(std::function<void()> action) {
        // Only meaningful while the same level stays loaded.
        if (levelReady() && deferred_.size() < 512) deferred_.push_back(std::move(action));
    }

    // ---- optional engine features -----------------------------------------
    void resolveSpriteTint(const PatternScanner& scanner) {
        if (!exactBuild_) return;
        const auto address = [&](const sdk::Pattern& pattern) {
            const auto* match = scanner.findUnique(pattern.ida);
            return reinterpret_cast<std::uintptr_t>(match) == base_ + pattern.rva ? match : nullptr;
        };
        f_.registerWaxCell = reinterpret_cast<sprite::RegisterCell_t>(address(sprite::RegisterCell));
        f_.decodeWaxCell = reinterpret_cast<sprite::DecodeCell_t>(address(sprite::DecodeCell));
        f_.readGameFile = reinterpret_cast<sprite::ReadFile_t>(address(sprite::ReadFile));
        const auto* match = scanner.findUnique(sprite::LevelPalette.ida);
        if (reinterpret_cast<std::uintptr_t>(match) == base_ + sprite::LevelPalette.matchRva) {
            const auto palette = sdk::resolveData(match, sprite::LevelPalette);
            if (palette == base_ + sprite::LevelPalette.rva) {
                g_.levelPalette = reinterpret_cast<const std::uint8_t*>(palette);
            }
        }
        spriteTintReady_ = f_.registerWaxCell && f_.decodeWaxCell && f_.readGameFile && g_.levelPalette;
        status_.push_back({english(Text::DebugSpriteTint), spriteTintReady_,
                           spriteTintReady_ ? Text::DebugResolved : Text::DebugDisabled, Text::DebugSpriteTint});
    }

    void resolveClip3D(const PatternScanner& scanner) {
        auto code = [&](auto& out, const sdk::Pattern& pattern) {
            const auto* match = scanner.findUnique(pattern.ida);
            auto address = reinterpret_cast<std::uintptr_t>(match);
            if (exactBuild_ && address != base_ + pattern.rva) address = 0;
            out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(address);
        };
        auto data = [&](auto& out, const sdk::DataPattern& pattern) {
            const auto* match = scanner.findUnique(pattern.ida);
            std::uintptr_t address = match ? sdk::resolveData(match, pattern) : 0;
            if (exactBuild_ && address != base_ + pattern.rva) address = 0;
            out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(address);
        };
        code(f_.clipFlat, clip::ClipFlat);
        code(f_.clipTextured, clip::ClipTextured);
        code(f_.clipGouraud, clip::ClipGouraud);
        code(f_.clipTexGouraud, clip::ClipTexGouraud);
        code(f_.clipToWalls, clip::ClipToWalls);
        data(g_.clipXSlope0, clip::ClipXSlope0);
        data(g_.clipXSlope1, clip::ClipXSlope1);
        data(g_.clipYTop, clip::ClipYTop);
        data(g_.clipYBot, clip::ClipYBot);
        data(g_.renderMode, clip::RenderMode);
        data(g_.flatNearFlag, clip::FlatNearFlag);
        clip3dReady_ = f_.clipFlat && f_.clipTextured && f_.clipGouraud && f_.clipTexGouraud &&
                       g_.clipXSlope0 && g_.clipXSlope1 && g_.clipYTop && g_.clipYBot &&
                       g_.renderMode && g_.flatNearFlag;
        status_.push_back({english(Text::DebugClip3D), clip3dReady_,
                           clip3dReady_ ? Text::DebugResolved : Text::DebugDisabled, Text::DebugClip3D});
    }

    void resolveMenu(const PatternScanner& scanner) {
        // Strict: unlike the gameplay globals, a mismatch only costs one menu feature.
        auto code = [&](auto& out, const sdk::Pattern& p) {
            const auto* match = scanner.findUnique(p.ida);
            auto address = reinterpret_cast<std::uintptr_t>(match);
            if (exactBuild_ && address != base_ + p.rva) address = 0;
            out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(address);
            if (!address) Logger::instance().write(LogLevel::warning, std::string("Menu symbol missing: ") + p.name);
            return address != 0;
        };
        auto data = [&](auto& out, const sdk::DataPattern& p) {
            const auto* match = scanner.findUnique(p.ida);
            std::uintptr_t address = match ? sdk::resolveData(match, p) : 0;
            if (exactBuild_ && address != base_ + p.rva) address = 0;
            out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(address);
            if (!address) Logger::instance().write(LogLevel::warning, std::string("Menu symbol missing: ") + p.name);
            return address != 0;
        };
        bool button = data(f_.menuItemInit, menu::data::MenuItemTemplateInit);
        button &= code(f_.menuItemDestroy, menu::pat::MenuItemTemplateDestroy);
        button &= code(f_.kexStrAssign, menu::pat::KexStrAssign);
        button &= code(f_.menuAddItem, menu::pat::MenuPanelAddItem);
        button &= code(f_.menuRebuild, menu::pat::MenuPanelRebuild);
        button &= data(g_.mainMenuPanel, menu::data::g_mainMenuPanel);

        bool launch = code(f_.menuCloseAll, menu::pat::MenuCloseAll);
        launch &= data(g_.menuCurrent, menu::data::g_menuCurrentPanel);
        launch &= data(g_.menuNext, menu::data::g_menuNextPanel);
        launch &= data(g_.inTitle, menu::data::g_inTitleScreen);
        launch &= data(g_.menuStartLevel, menu::data::g_menuStartLevel);
        launch &= data(g_.skipBriefing, menu::data::g_skipBriefing);
        launch &= data(g_.cutscenes, menu::data::g_cutscenesEnabled);

        data(g_.pistol, menu::data::g_pistolOwned);
        data(g_.abortToMenu, menu::data::g_abortToMenu);
        if (exactBuild_) {
            code(f_.voiceLanguageCode, menu::pat::VoiceLanguageCode);
            code(f_.cvarBool, menu::pat::CvarBool);
        }

        bool titleBg = code(f_.titleDraw, menu::pat::TitleDraw);
        titleBg &= data(g_.rhi, menu::data::g_rhi);
        titleBg &= data(g_.titleTexture, menu::data::g_titleTexture);

        // The layouts are only known for the analysed build.
        menuButtonReady_ = button && exactBuild_;
        menuLaunchReady_ = launch && exactBuild_;
        titleBgReady_ = titleBg && launch && exactBuild_;
        status_.push_back({english(Text::DebugMainMenuButton), menuButtonReady_, menuButtonReady_ ? Text::DebugResolved : Text::DebugDisabled, Text::DebugMainMenuButton});
        status_.push_back({english(Text::DebugMenuMissionLaunch), menuLaunchReady_, menuLaunchReady_ ? Text::DebugResolved : Text::DebugDisabled, Text::DebugMenuMissionLaunch});
        status_.push_back({english(Text::DebugMenuBackground), titleBgReady_, titleBgReady_ ? Text::DebugResolved : Text::DebugDisabled, Text::DebugMenuBackground});
    }

    void resolveLivePause(const PatternScanner& scanner) {
        auto optCode = [&](auto& out, const sdk::Pattern& p) {
            const auto* match = scanner.findUnique(p.ida);
            if (!match) return false;
            out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(const_cast<std::byte*>(match));
            return true;
        };
        auto optData = [&](auto& out, const sdk::DataPattern& p) {
            const auto* match = scanner.findUnique(p.ida);
            if (!match) return false;
            out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(sdk::resolveData(match, p));
            return true;
        };
        bool ok = true;
        ok &= optCode(f_.audioPauseAll, sdk::pat::AudioPauseAll);
        ok &= optCode(f_.audioResumeAll, sdk::pat::AudioResumeAll);
        ok &= optCode(f_.playerReadInput, sdk::pat::PlayerReadInput);
        ok &= optData(g_.playerFrozen, sdk::data::g_playerFrozen);
        ok &= optData(g_.promptCount, sdk::data::g_promptCount);
        livePauseReady_ = ok;
        status_.push_back({english(Text::DebugLivePause), livePauseReady_,
                           livePauseReady_ ? Text::DebugResolved : Text::DebugDisabled, Text::DebugLivePause});
    }

    void resolveAutomap(const PatternScanner& scanner) {
        auto optCode = [&](auto& out, const sdk::Pattern& p) {
            const auto* match = scanner.findUnique(p.ida);
            auto address = reinterpret_cast<std::uintptr_t>(match);
            if (exactBuild_ && address != base_ + p.rva) address = 0;
            out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(address);
            return address != 0;
        };
        auto optData = [&](auto& out, const sdk::DataPattern& p) {
            const auto* match = scanner.findUnique(p.ida);
            std::uintptr_t address = match ? sdk::resolveData(match, p) : 0;
            if (exactBuild_ && address != base_ + p.rva) address = base_ + p.rva;
            out = reinterpret_cast<std::remove_reference_t<decltype(out)>>(address);
            return address != 0;
        };
        bool ok = true;
        ok &= optCode(f_.automapDrawPlayer, sdk::pat::AutomapDrawPlayer);
        ok &= optCode(f_.automapDrawLine, sdk::pat::AutomapDrawLine);
        ok &= optCode(f_.automapDrawCircle, sdk::pat::AutomapDrawCircle);
        ok &= optCode(f_.automapDrawDot, sdk::pat::AutomapDrawDot);
        ok &= optData(g_.automapActive, sdk::data::g_automapActive);
        ok &= optData(g_.remasterMode, sdk::data::g_remasterMode);
        ok &= optData(g_.pdaActive, sdk::data::g_pdaActive);
        ok &= optData(g_.automapPalette, sdk::data::g_automapPalette);
        ok &= optData(g_.mapScreenCx, sdk::data::g_mapScreenCx);
        ok &= optData(g_.mapScreenCy, sdk::data::g_mapScreenCy);
        ok &= optData(g_.mapScaleX, sdk::data::g_mapScaleX);
        ok &= optData(g_.mapScaleY, sdk::data::g_mapScaleY);
        ok &= optData(g_.mapX0, sdk::data::g_mapX0);
        ok &= optData(g_.mapZ0, sdk::data::g_mapZ0);
        ok &= optData(g_.mapAllLayers, sdk::data::g_mapAllLayers);
        ok &= optData(g_.mapLayer, sdk::data::g_mapLayer);
        ok &= optData(g_.mapZoom, sdk::data::g_mapZoom);
        automapReady_ = ok;
        status_.push_back({english(Text::DebugAutomapMarkers), automapReady_, automapReady_ ? Text::DebugResolved : Text::DebugDisabled, Text::DebugAutomapMarkers});
    }

    void publishAutomap(bool clear = false) {
        AutomapSnapshot snap;
        if (!clear && automapReady_ && levelReady()) {
            snap.active = (*g_.automapActive != 0 && *g_.pdaActive == 0);
            snap.remaster = (*g_.remasterMode == 1);
            snap.allLayers = (*g_.mapAllLayers != 0);
            snap.layer = *g_.mapLayer;
            snap.centerX = *g_.mapX0;
            snap.centerZ = *g_.mapZ0;
            snap.zoom = *g_.mapZoom;
            snap.screenCx = *g_.mapScreenCx;
            snap.screenCy = *g_.mapScreenCy;
            snap.scaleX = *g_.mapScaleX;
            snap.scaleY = *g_.mapScaleY;
            snap.teammates.reserve(remotes_.size());
            for (const auto& [handle, remote] : remotes_) {
                (void)handle;
                if (!remote.obj) continue;
                AutomapMarker m;
                m.playerId = remote.playerId;
                m.identity = remote.identity;
                m.pos = toNet(remote.obj->pos);
                m.yaw = angle(remote.obj->yaw);
                m.layer = remote.obj->sector ? remote.obj->sector->layer : snap.layer;
                m.alive = remote.alive;
                snap.teammates.push_back(std::move(m));
            }
        }
        std::scoped_lock lock(automapMutex_);
        publishedAutomap_ = std::move(snap);
    }

    // Native Automap_DrawPlayer hook: renders every living teammate using the engine's own
    // AutomapDrawLine / AutomapDrawCircle / AutomapDrawDot primitives with their RGB color.
    static void hookAutomapDrawPlayer() {
        auto& b = *g_bridge;
        b.f_.automapDrawPlayer();
        if (!b.automapReady_ || b.loading_ || !b.g_.automapPalette) return;

        std::vector<AutomapMarker> mates;
        {
            std::scoped_lock lock(b.automapMutex_);
            mates = b.publishedAutomap_.teammates;
        }
        if (mates.empty()) return;

        const std::int32_t mapLayer = *b.g_.mapLayer;
        const bool allLayers = *b.g_.mapAllLayers != 0;
        const std::int32_t mapX0 = *b.g_.mapX0;
        const std::int32_t mapZ0 = *b.g_.mapZ0;
        const std::int32_t mapZoom = *b.g_.mapZoom;
        const std::int32_t cx = *b.g_.mapScreenCx;
        const std::int32_t cy = *b.g_.mapScreenCy;
        const std::int64_t scaleX = (static_cast<std::int64_t>(static_cast<std::int32_t>(*b.g_.mapScaleX * 65536.0f)) *
                                     static_cast<std::int64_t>(mapZoom)) >> 16;
        const std::int64_t scaleY = -((static_cast<std::int64_t>(static_cast<std::int32_t>(*b.g_.mapScaleY * 65536.0f)) *
                                       static_cast<std::int64_t>(mapZoom)) >> 16);
        const std::int64_t projRadius = (scaleX * static_cast<std::int64_t>(kPlayerRadius)) >> 16;

        // Save original palette entries 6 (center dot), 7 (circle), 8 (facing line).
        std::uint8_t* pal = b.g_.automapPalette + 6 * 3;
        std::array<std::uint8_t, 9> savedPal{};
        std::memcpy(savedPal.data(), pal, savedPal.size());

        for (const auto& m : mates) {
            if (!m.alive) continue;
            if (!allLayers && m.layer != mapLayer) continue;

            // Color indices 6, 7, 8 are read immediately into KEX's vertex buffer.
            for (int entry = 0; entry < 3; ++entry) {
                pal[entry * 3 + 0] = m.identity.color[0];
                pal[entry * 3 + 1] = m.identity.color[1];
                pal[entry * 3 + 2] = m.identity.color[2];
            }

            const double rad = static_cast<double>(m.yaw) * 2.0 * std::numbers::pi / 16384.0;
            const auto fwdX = static_cast<std::int32_t>(std::sin(rad) * 4.0 * 65536.0);
            const auto fwdZ = static_cast<std::int32_t>(std::cos(rad) * 4.0 * 65536.0);

            const auto x1 = static_cast<std::int32_t>((static_cast<std::int64_t>(m.pos.x - mapX0) * scaleX) >> 32) + cx;
            const auto y1 = static_cast<std::int32_t>((static_cast<std::int64_t>(m.pos.z - mapZ0) * scaleY) >> 32) + cy;
            const auto x2 = static_cast<std::int32_t>((static_cast<std::int64_t>(m.pos.x + fwdX - mapX0) * scaleX) >> 32) + cx;
            const auto y2 = static_cast<std::int32_t>((static_cast<std::int64_t>(m.pos.z + fwdZ - mapZ0) * scaleY) >> 32) + cy;

            b.f_.automapDrawLine(x1, y1, x2, y2, 8);
            if (projRadius > 0x17fff) b.f_.automapDrawCircle(m.pos.x, m.pos.z, kPlayerRadius, 7);
            b.f_.automapDrawDot(m.pos.x, m.pos.z, 6);
        }

        std::memcpy(pal, savedPal.data(), savedPal.size());
    }

    // KEX menu functions belong to the main thread: from any other one, leave it to its next tick.
    void closeMenus() {
        if (!menuLaunchReady_) return;
        if (mainThread_ != GetCurrentThreadId()) {
            closeMenusPending_.store(true, std::memory_order_release);
            return;
        }
        if (*g_.menuCurrent || *g_.menuNext) f_.menuCloseAll(true);
    }

    bool deferWarp(int number) {
        if (lastDeferredWarp_ != number) {
            char text[96];
            std::snprintf(text, sizeof text, "Level %d deferred: not in a mission or the main menu (mode %d)",
                          number, *g_.gameMode);
            Logger::instance().write(LogLevel::info, text);
        }
        lastDeferredWarp_ = number;
        return false;
    }

    // Does what the native menu does: the title loop on the game thread returns the chosen
    // mission as soon as g_menuStartLevel is set, and the engine runs its normal sequence.
    bool launchFromMenu(int number, std::int8_t skill) {
        auto* agent = currentAgent();
        if (!menuLaunchReady_ || mainThread_ != GetCurrentThreadId() || !*g_.inTitle || !agent ||
            number > *g_.levelCount) {
            return deferWarp(number);
        }
        // A second request before the game thread picked up the first one.
        if (*g_.menuStartLevel > 0) return *g_.menuStartLevel == number;
        if (!agent->name[0]) std::strcpy(agent->name, "Kyle Katarn"); // as the native start does
        agent->difficulty = skill;
        armSkips(true);
        sequenceShifted_ = false;
        *g_.menuStartLevel = number;
        closeMenus();
        lastDeferredWarp_ = 0;
        char text[96];
        std::snprintf(text, sizeof text, "Starting mission %d from the menu, difficulty %d", number, int(skill));
        Logger::instance().write(LogLevel::info, text);
        return true;
    }

    // Both flags stay set only until the requested level has loaded.
    void armSkips(bool startingKit) {
        startingKit_ = startingKit;
        if (skipsArmed_ || !g_.skipBriefing || !g_.cutscenes) return;
        savedSkipBriefing_ = *g_.skipBriefing;
        savedCutscenes_ = *g_.cutscenes;
        *g_.skipBriefing = 1;
        // Only the shipped campaign has cutscenes of its own: a custom map or the Vault
        // level would show those of whichever mission slot it borrows.
        if (!mapId_.empty() || avengerActive_ || (rules_ && !rules_->cutscenes)) *g_.cutscenes = 0;
        skipsArmed_ = true;
    }
    void restoreSkips() {
        startingKit_ = false;
        if (!skipsArmed_) return;
        *g_.skipBriefing = savedSkipBriefing_;
        *g_.cutscenes = savedCutscenes_;
        skipsArmed_ = false;
    }

    // A pilot who never reached this mission has an empty saved inventory: give the
    // new-pilot kit instead of bare fists.
    void grantStartingKit() {
        const auto index = static_cast<std::size_t>(*g_.levelIndex - 1);
        if (!g_.pistol || index == kJabbasShip || *g_.pistol || g_.info->ownRifle || g_.info->ammoEnergy) return;
        *g_.pistol = 1;
        g_.info->ammoEnergy = 100;
        pendingWeapon_ = static_cast<std::int32_t>(sdk::WeaponId::Pistol);
        Logger::instance().write(LogLevel::info, "Empty pilot inventory: granted the starting pistol");
    }

    // Main thread. Adds the entry to the live panel, which also covers a DLL that loaded
    // after the engine built its menus (they are built once, at startup).
    void ensureMenuButton() {
        if (!menuButtonReady_) return;
        std::byte* panel = *g_.mainMenuPanel;
        if (!panel) return;
        const auto language = gameLanguage();
        const auto read = [panel](std::size_t offset) -> auto& {
            return *reinterpret_cast<std::uint32_t*>(panel + offset);
        };
        const auto count = read(menu::kPanelCount);
        auto*& entries = *reinterpret_cast<menu::PanelEntry**>(panel + menu::kPanelItems);
        std::uint32_t start = count;
        if (read(menu::kPanelId) == menu::kMainMenuPanelId && entries && count <= 32) {
            for (std::uint32_t i = 0; i < count; ++i) {
                const char* name = entries[i].item
                    ? *reinterpret_cast<const char* const*>(entries[i].item + menu::kItemNameData) : nullptr;
                if (!name) continue;
                if (std::strcmp(name, kMenuItemName) == 0) {
                    if (menuLanguage_ != language) {
                        auto* item = entries[i].item;
                        const auto* label = text(Text::Multiplayer, language);
                        const auto* hint = text(Text::MainMenuHint, language);
                        f_.kexStrAssign(item + menu::kItemLabel, label, std::strlen(label));
                        f_.kexStrAssign(item + menu::kItemHint, hint, std::strlen(hint));
                        menuLanguage_ = language;
                    }
                    return;
                }
                if (std::strcmp(name, "start") == 0) start = i;
            }
        }
        if (start >= count) {
            menuButtonReady_ = false;
            Logger::instance().write(LogLevel::warning, "Unexpected main menu layout; no multiplayer entry");
            return;
        }

        std::byte* item = buildMenuItem(language);
        if (!item) {
            menuButtonReady_ = false;
            return;
        }
        f_.menuAddItem(panel, item); // appends and may reallocate the array
        const std::uint32_t added = read(menu::kPanelCount) - 1, wanted = start + 1;
        std::rotate(entries + wanted, entries + added, entries + added + 1);
        if (read(menu::kPanelSelected) >= wanted) ++read(menu::kPanelSelected);
        f_.menuRebuild(panel);
        menuLanguage_ = language;
        Logger::instance().write(LogLevel::info, "Added Multiplayer to the main menu");
    }

    // Hide the native advance action while a completed co-op mission is still running.
    void syncPauseMenu() {
        if (!exactBuild_ || !g_.mainMenuPanel || !g_.missionCompleted) return;
        std::byte* panel = g_.mainMenuPanel[(menu::kPauseMenuPanelId - menu::kMainMenuPanelId) *
                                            static_cast<int>(menu::kPanelSlotStride)];
        if (!panel || *reinterpret_cast<std::int32_t*>(panel + menu::kPanelId) != menu::kPauseMenuPanelId) return;
        const auto count = *reinterpret_cast<std::uint32_t*>(panel + menu::kPanelCount);
        auto* entries = *reinterpret_cast<menu::PanelEntry**>(panel + menu::kPanelItems);
        if (!entries || count > 32) return;
        const bool hide = inSession() && *g_.gameMode == 1 && *g_.missionCompleted != 0;
        if (!hide && !savedEndMissionHidden_) return;
        for (std::uint32_t i = 0; i < count; ++i) {
            std::byte* item = entries[i].item;
            const char* name = item ? *reinterpret_cast<const char* const*>(item + menu::kItemNameData) : nullptr;
            if (name && std::strcmp(name, "endMission") == 0) {
                auto& hidden = *reinterpret_cast<std::uint8_t*>(item + menu::kItemHidden);
                if (hide) {
                    if (!savedEndMissionHidden_) savedEndMissionHidden_ = hidden;
                    hidden = 1;
                } else {
                    hidden = *savedEndMissionHidden_;
                    savedEndMissionHidden_.reset();
                }
                return;
            }
        }
    }

    std::byte* buildMenuItem(Language language) {
        alignas(16) std::byte storage[menu::kTemplateSize]{};
        f_.menuItemInit(storage);
        const auto assign = [&](std::size_t offset, const char* text) {
            f_.kexStrAssign(storage + offset, text, std::strlen(text));
        };
        assign(menu::kTemplateName, kMenuItemName);
        assign(menu::kTemplateLabel, text(Text::Multiplayer, language));
        assign(menu::kTemplateHint, text(Text::MainMenuHint, language));
        const auto build = **reinterpret_cast<menu::fn::MenuItemTemplateBuild_t**>(storage);
        std::byte* item = build(storage);
        f_.menuItemDestroy(storage);
        if (!item) return nullptr;
        // A stateless std::function: vtable in the inline storage, impl pointing at it.
        *reinterpret_cast<const menu::FuncImplVtable**>(item + menu::kItemCallback) = &kMenuCallback;
        *reinterpret_cast<std::byte**>(item + menu::kItemCallbackImpl) = item + menu::kItemCallback;
        return item;
    }

    static void* menuCallbackClone(void* where) {
        *static_cast<const menu::FuncImplVtable**>(where) = &kMenuCallback;
        return where;
    }
    static void* menuCallbackCopy(const void*, void* where) { return menuCallbackClone(where); }
    static void* menuCallbackMove(void*, void* where) { return menuCallbackClone(where); }
    static void menuCallbackCall(void*, void*, const std::uint32_t*) {
        std::function<void()> callback;
        {
            std::scoped_lock lock(g_bridge->callbackMutex_);
            callback = g_bridge->openMultiplayer_;
        }
        Logger::instance().write(LogLevel::info, callback ? "Multiplayer selected" : "Multiplayer: no handler");
        if (!callback) return;
        try {
            callback(); // never let an exception unwind into the engine
        } catch (const std::exception& error) {
            Logger::instance().write(LogLevel::error, error.what());
        }
    }
    static const void* menuCallbackNull(const void*) { return nullptr; }
    static void menuCallbackDestroy(void*, bool) {} // lives inside the item
    static constexpr menu::FuncImplVtable kMenuCallback{
        &menuCallbackCopy, &menuCallbackMove, &menuCallbackCall,
        &menuCallbackNull, &menuCallbackDestroy, &menuCallbackNull};

    sdk::AgentRecord* currentAgent() const {
        const auto index = *g_.agentIndex;
        return index >= 0 && index < 14 ? &g_.agents[index] : nullptr;
    }

    RSector* sectorAt(std::int32_t index) const {
        return *g_.sectors && index >= 0 && index < *g_.sectorCount ? *g_.sectors + index : nullptr;
    }
    std::int32_t sectorIndex(const RSector* sector) const {
        if (!sector || !*g_.sectors) return -1;
        const auto index = sector - *g_.sectors;
        return index >= 0 && index < *g_.sectorCount ? static_cast<std::int32_t>(index) : -1;
    }
    RSector* findSector(const sdk::Vec3Fx& pos, std::int32_t hint) const {
        if (RSector* sector = sectorAt(hint); sector && pos.y >= sector->ceilingHeight &&
            pos.y <= sector->floorHeight && f_.sectorPointInside(sector, pos.x, pos.z)) return sector;
        if (RSector* sector = f_.sectorWhich3D(pos.x, pos.y, pos.z)) return sector;
        return f_.sectorWhich2D(pos.x, pos.z);
    }

    static std::int64_t distance(const sdk::Vec3Fx& a, const sdk::Vec3Fx& b) {
        return std::abs(std::int64_t(a.x) - b.x) + std::abs(std::int64_t(a.y) - b.y) + std::abs(std::int64_t(a.z) - b.z);
    }

    SecObject* proxyFor(std::uint8_t playerId) const {
        for (const auto& [handle, remote] : remotes_) {
            if (remote.playerId == playerId) return remote.obj;
        }
        return nullptr;
    }
    const Remote* remoteFor(const SecObject* obj) const {
        for (const auto& [handle, remote] : remotes_) {
            if (remote.obj == obj) return &remote;
        }
        return nullptr;
    }

    SecObject* nearestEnemy(const sdk::Vec3Fx& pos, std::int64_t limit) const {
        SecObject* best{};
        for (const auto& enemy : enemies_) {
            if (enemy.obj && distance(enemy.obj->pos, pos) < limit) {
                limit = distance(enemy.obj->pos, pos);
                best = enemy.obj;
            }
        }
        return best;
    }

    // The sprite slot to show a player with: their own WAX when this machine has the very same
    // file, otherwise the stock character they stand in with.
    int pickWax(const net::Identity& identity) {
        if (identity.character) {
            if (const int custom = customWax(identity.character); custom >= 0) return custom;
        }
        const std::size_t wanted = identity.sprite;
        if (wanted < net::kSprites.size() && waxes_[wanted]) return static_cast<int>(wanted);
        for (std::size_t i = 0; i < net::kSprites.size(); ++i) {
            if (waxes_[i]) return static_cast<int>(i);
        }
        return -1;
    }

    // Slots after the stock sprites belong to characters the player installed.
    static constexpr int kStockSprites = static_cast<int>(net::kSprites.size());

    // Points the engine's loader buffer at the slot's WAX file.
    bool selectWaxFile(int slot) {
        if (slot < kStockSprites) return (f_.fileResolve(net::kSprites[slot], "spr\\", g_.filePath) & 0xFF) != 0;
        std::string path;
        try {
            path = customs_[static_cast<std::size_t>(slot - kStockSprites)].path.string();
        } catch (const std::exception&) {
            return false;
        }
        if (path.empty() || path.size() > 250) return false;
        std::memcpy(g_.filePath, path.c_str(), path.size() + 1);
        return true;
    }

    int customWax(net::CharacterId id) {
        const auto known = std::find_if(customs_.begin(), customs_.end(), [id](const CustomSprite& c) { return c.id == id; });
        const std::size_t index = static_cast<std::size_t>(known - customs_.begin());
        if (known == customs_.end()) {
            if (!characterResolver_ || customs_.size() >= 16) return -1;
            const auto path = characterResolver_(id);
            if (!path) return -1;
            customs_.push_back({id, *path, false});
            waxes_.resize(kStockSprites + customs_.size(), nullptr);
        }
        const int slot = kStockSprites + static_cast<int>(index);
        if (waxes_[static_cast<std::size_t>(slot)]) return slot;
        auto& custom = customs_[index];
        if (custom.failed) return -1;
        const std::string previousPath(g_.filePath);
        if (selectWaxFile(slot)) waxes_[static_cast<std::size_t>(slot)] = f_.waxLoad();
        std::memcpy(g_.filePath, previousPath.c_str(), previousPath.size() + 1);
        custom.failed = !waxes_[static_cast<std::size_t>(slot)];
        Logger::instance().write(custom.failed ? LogLevel::warning : LogLevel::info,
            std::string(custom.failed ? "Custom character not loaded: " : "Custom character loaded: ") +
            characterIdText(id));
        return custom.failed ? -1 : slot;
    }

    const sdk::DamageModule* damageModule(const sdk::ActorDispatch* actor) const {
        if (!actor) return nullptr;
        for (const auto* module : actor->modules) {
            if (module && reinterpret_cast<std::uintptr_t>(module->func) == damageFuncAddress_) {
                return reinterpret_cast<const sdk::DamageModule*>(module);
            }
        }
        return nullptr;
    }
    void* enemyHandler(const Enemy& enemy) const {
        return enemy.actor ? reinterpret_cast<void*>(f_.actorHandleMessage) : nullptr;
    }
    void killEnemy(Enemy& enemy) {
        enemy.killed = true;
        Suppress guard(*this);
        if (enemy.actor) {
            enemy.actor->flags &= ~1u; // a sleeping actor never plays its death
            f_.objectSendMessage(enemy.obj, sdk::Msg::kInstantKill, enemyHandler(enemy));
        } else {
            // Non-Actor enemies (Mousebot, Turret, Welder, bosses) ignore Msg::kInstantKill (0x18)
            // and handle death via Msg::kExplosion (0x17), which spawns their destroyed sprite (e.g. dedmouse.fme).
            *g_.msgArg1 = 10000 << 16;
            *g_.msgArg2 = 0;
            if (g_.explosionPos) *g_.explosionPos = enemy.obj->pos;
            f_.objectSendMessage(enemy.obj, sdk::Msg::kExplosion, nullptr);
        }
    }

    int stopIndex(const sdk::InfElevator* e) const {
        int index = 0, result = 63;
        forEachElement<sdk::InfStop>(e->stops, [&](sdk::InfStop* stop) {
            if (stop == e->nextStop && index < 63) result = index;
            ++index;
        });
        return result;
    }
    static void setStop(sdk::InfElevator* e, int wanted) {
        if (!e->stops) return;
        auto* node = e->stops->head;
        for (int i = 0; node && i < wanted; ++i) node = node->next;
        if (!node) return;
        // The elevator advances from the stop list cursor, as ElevatorGotoStop sets it.
        e->stops->iter = node;
        e->stops->iterPrev = node;
        e->nextStop = static_cast<sdk::InfStop*>(node->payload());
    }

    std::uint8_t* keyByte(std::int32_t item) const {
        auto& i = *g_.info;
        switch (static_cast<sdk::ItemId>(item)) {
        case sdk::ItemId::RedKey: return &i.redKey;
        case sdk::ItemId::YellowKey: return &i.yellowKey;
        case sdk::ItemId::BlueKey: return &i.blueKey;
        case sdk::ItemId::Code1: return &i.code1;
        case sdk::ItemId::Code2: return &i.code2;
        case sdk::ItemId::Code3: return &i.code3;
        case sdk::ItemId::Code4: return &i.code4;
        case sdk::ItemId::Code5: return &i.code5;
        case sdk::ItemId::Code6: return &i.code6;
        default: return nullptr;
        }
    }

    template<class F>
    void forEachObject(F&& f) const {
        for (std::int32_t s = 0; s < *g_.sectorCount; ++s) {
            const RSector& sector = (*g_.sectors)[s];
            if (!sector.objectList) continue;
            for (std::int32_t i = 0; i < sector.objectCapacity; ++i) {
                if (SecObject* obj = sector.objectList[i]) f(obj);
            }
        }
    }

    // Removes the objective item a teammate already picked up, so it cannot count twice.
    bool collectObjective(int goalIndex) {
        const int wanted = goalIndex == 5 ? 3 : goalIndex; // ItemTask's item -> goal mapping
        if (wanted < 0 || wanted > 4) return false;
        SecObject* found{};
        forEachObject([&](SecObject* obj) {
            const auto* item = itemLogic(obj);
            if (item && item->category == sdk::ItemCategory::Objective && static_cast<int>(item->itemId) == wanted) found = obj;
        });
        if (!found) return false;
        if (auto* flag = itemLogic(found)->flag) *flag = 1;
        forget(found);
        f_.objectFree(found);
        return true;
    }

    void revive() {
        *g_.playerDead = 0;
        *g_.health = 100;
        *g_.shields = 100;
        *reinterpret_cast<std::int32_t*>(reinterpret_cast<std::byte*>(g_.health) + 0x14) = 0; // health fraction
    }

    void rememberEffect(fixed16_16 x, fixed16_16 z, int owner) {
        effects_[nextEffect_++ % effects_.size()] = {x, z, owner, *g_.curTick};
    }
    int explosionOwner() const {
        if (!g_.explosionPos) return kOwnerNone;
        for (const auto& effect : effects_) {
            if (effect.x == g_.explosionPos->x && effect.z == g_.explosionPos->z &&
                *g_.curTick - effect.tick < sdk::kTicksPerSecond) return effect.owner;
        }
        return kOwnerNone;
    }
    int projectileOwner(const sdk::ProjectileLogic* proj) const {
        if (!proj) return kOwnerNone;
        if (const auto found = owners_.find(proj->logic.obj); found != owners_.end()) return found->second;
        if (proj->source == player()) return kOwnerSelf;
        return enemyByObject_.contains(proj->source) ? kOwnerEnemy : kOwnerNone;
    }

    // ---- level lifetime ----------------------------------------------------
    sdk::Wax* playerWax(int spriteIndex, net::Color color) {
        auto* stock = waxes_[spriteIndex];
        const bool custom = spriteIndex >= kStockSprites;
        // A custom WAX always gets its own cache keys, tinted or not.
        if (!spriteTintReady_ || (color == kUntinted && !custom)) return stock;

        const auto [entry, added] = tintedWaxes_.try_emplace({spriteIndex, color}, stock);
        if (!added) return entry->second;
        // The native texture cache can outlive a level. Include the palette in
        // the key so a classic sprite never reuses another level's remap.
        const SpritePalette palette(g_.levelPalette, 256 * 3);
        std::uint64_t paletteHash = 14695981039346656037ull;
        for (const auto byte : palette) paletteHash = (paletteHash ^ byte) * 1099511628211ull;
        const WaxTint tint{color, spritePaletteRemap(palette, color), paletteHash,
                           custom ? customs_[static_cast<std::size_t>(spriteIndex - kStockSprites)].id : 0};
        const std::string previousPath(g_.filePath);
        if (selectWaxFile(spriteIndex)) {
            activeWaxTint = &tint;
            auto* wax = f_.waxLoad();
            activeWaxTint = nullptr;
            if (wax) entry->second = wax;
        }
        std::memcpy(g_.filePath, previousPath.c_str(), previousPath.size() + 1);
        return entry->second;
    }

    void clearLevel() {
        tablesBuilt_ = false;
        customs_.clear();
        waxes_.assign(kStockSprites, nullptr);
        tintedWaxes_.clear();
        enemies_.clear();
        corpseSectors_.clear();
        farMeshes_.clear();
        footprints_.clear();
        deckBacks_.clear();
        decks_.clear();
        offscreen_.clear();
        corpseTimes_.clear();
        clearGates_.fill(nullptr);
        enemyByObject_.clear();
        targets_.clear();
        remotes_.clear();
        elevatorIds_.clear();
        elevatorDrift_.clear();
        generators_.clear();
        generatorsParked_ = false;
        levelWeapons_.clear();
        pending_.clear();
        owners_.clear();
        effects_ = {};
        deferred_.clear();
        events_.clear();
        pendingWeapon_ = -1;
        startSector_ = -1;
        localCheckpoint_.reset();
        remoteCheckpoints_ = {};
        coopPauseMenuOpen_.store(false, std::memory_order_release);
        skippedAudioPauses_.store(0, std::memory_order_release);
        publishAutomap(true);
    }

    // Game thread, right after a level finished loading.
    void buildLevel(bool loadSprites, const char* loadedLevel = nullptr) {
        if (!*g_.sectors || *g_.sectorCount <= 0) return;
        // Only a fresh level load supplies a name. Never adjust a running mission on attach.
        const bool hothHost = loadedLevel && _stricmp(loadedLevel, "HOTHBASE") == 0 && !client();
        const bool aureliaHost = loadedLevel && _stricmp(loadedLevel, "AURELIA") == 0 && !client();
        if (loadSprites) {
            for (std::size_t i = 0; i < net::kSprites.size(); ++i) {
                if (selectWaxFile(static_cast<int>(i))) waxes_[i] = f_.waxLoad();
                if (!waxes_[i]) Logger::instance().write(LogLevel::warning, std::string("Sprite not loaded: ") + net::kSprites[i]);
            }
        }
        forEachObject([&](SecObject* obj) {
            forEachLogic(obj, [&](sdk::Logic* logic) {
                const auto type = static_cast<std::uint32_t>(logic->type);
                if (type <= static_cast<std::uint32_t>(sdk::LogicType::Welder) && !enemyByObject_.contains(obj)) {
                    enemyByObject_[obj] = static_cast<std::uint32_t>(enemies_.size());
                    auto* actor = logic->type == sdk::LogicType::Actor ? reinterpret_cast<sdk::ActorDispatch*>(logic) : nullptr;
                    const std::uint32_t flags2 = obj->sector ? obj->sector->flags2 : 0;
                    // HOTHBASE marks only the finale (including apron and bays) for fast corpse
                    // cleanup. Both riflemen are generic actors, but only commandos spawn
                    // with 27 HP (stormtroopers have 18). Leave restored or damaged HP alone.
                    if (hothHost && (flags2 & kSectorFastCorpses)) {
                        constexpr fixed16_16 commandoHp = 27 * kOne;
                        auto* damage = const_cast<sdk::DamageModule*>(damageModule(actor));
                        if (damage && damage->dropItem == static_cast<int>(sdk::ItemId::Rifle) &&
                            damage->hitPoints == commandoHp)
                            damage->hitPoints = commandoHp * 3 / 2;
                    }
                    // Boba has separate logic, not an ActorDispatch. Steam initializes
                    // his fixed-point HP at +0x158 (RVA 68904, damage at 6985A).
                    if (aureliaHost && logic->type == sdk::LogicType::BobaFett) {
                        auto* field = reinterpret_cast<std::byte*>(logic) + 0x158;
                        fixed16_16 hp;
                        std::memcpy(&hp, field, sizeof hp);
                        if (hp == 200 * kOne) {
                            hp = 800 * kOne;
                            std::memcpy(field, &hp, sizeof hp);
                        }
                    }
                    const bool mustClear = flags2 & kSectorMustClear;
                    enemies_.push_back({obj, actor, toNet(obj->pos), sectorIndex(obj->sector), false, mustClear,
                                        static_cast<std::uint8_t>(clearGroup(flags2))});
                    enemies_.back().lair = (flags2 & kSectorBoss) != 0;
                    if (mustClear && clearGroup(flags2) == 2 && (flags2 & kSectorFastCorpses)) {
                        auto& trooper = enemies_.back();
                        trooper.reinforcement = true;
                        trooper.stepSector = obj->sector;
                        trooper.step = obj->pos;
                    }
                    if ((flags2 & kSectorBoss) && !client()) {
                        if (auto* damage = const_cast<sdk::DamageModule*>(damageModule(actor))) {
                            damage->hitPoints *= kBossHealthFactor;
                            enemies_.back().boss = true;
                            enemies_.back().startHp = damage->hitPoints;
                            quickenBoss(*actor);
                        }
                    }
                } else if (logic->type == sdk::LogicType::Generator) {
                    auto* remaining = reinterpret_cast<std::int32_t*>(reinterpret_cast<std::byte*>(logic) + 0x5C);
                    generators_.push_back({obj, remaining, *remaining});
                } else if (logic->type == sdk::LogicType::Item) {
                    if (reinterpret_cast<sdk::ItemLogic*>(logic)->category == sdk::ItemCategory::Weapon) levelWeapons_.insert(obj);
                }
            });
        });
        // Without marked enemies the gate stays unused rather than opening at once.
        for (std::int32_t s = 0; s < *g_.sectorCount; ++s) {
            const auto flags2 = (*g_.sectors)[s].flags2;
            if (flags2 & kSectorRetractingDeck) rememberDeck((*g_.sectors)[s]);
            if (flags2 & kSectorFastCorpses) corpseSectors_.push_back(&(*g_.sectors)[s]);
            if (flags2 & kSectorFarMeshes) {
                RSector& sector = (*g_.sectors)[s];
                for (int i = 0; sector.objectList && i < sector.objectCapacity; ++i)
                    if (auto* obj = sector.objectList[i]; obj && obj->type == sdk::ObjType::Model3D) {
                        double radius = kMeshRadius;
                        if (obj->asset) {
                            fixed16_16 modelRadius{};
                            std::memcpy(&modelRadius,
                                reinterpret_cast<const std::byte*>(obj->asset) + clip::kModelRadiusOffset,
                                sizeof(modelRadius));
                            if (modelRadius > 0) radius = std::max(radius, modelRadius / 65536.0);
                        }
                        const double lift = std::abs(obj->pos.y - sector.floorHeight) / 65536.0;
                        // Ridge sectors (NO_WALLS) and the entrance aprons tagged FAR_MESHES | OFFSCREEN
                        // hold slope pieces and lintel copies: ranged on the ground (kRidgeReach).
                        const bool ridge = ((sector.flags1 & kSectorNoWalls) != 0) ||
                                           ((flags2 & kSectorOffscreen) != 0);
                        farMeshes_.push_back({obj, std::max(radius, lift), ridge, lift});
                        footprints_.emplace(obj, footprintOf(*obj, std::max(radius, lift)));
                    }
            }
            if ((flags2 & kSectorOffscreen) && !(flags2 & kSectorFarMeshes)) {
                RSector& sector = (*g_.sectors)[s];
                for (int i = 0; sector.objectList && i < sector.objectCapacity; ++i)
                    if (auto* obj = sector.objectList[i]; obj && obj->type == sdk::ObjType::Model3D) {
                        double radius = 70.0;
                        if (obj->asset) {
                            fixed16_16 rFx = 0;
                            std::memcpy(&rFx, static_cast<const std::uint8_t*>(obj->asset) + sdk::clip::kModelRadiusOffset, sizeof(rFx));
                            if (rFx > 0) radius = std::max(6.0, rFx / 65536.0 + 2.0);
                        }
                        offscreen_.push_back({obj, radius});
                    }
            }
            if (!(flags2 & kSectorClearGate)) continue;
            const auto group = clearGroup(flags2);
            if (std::any_of(enemies_.begin(), enemies_.end(), [&](const Enemy& e) { return e.mustClear && e.group == group; })) {
                clearGates_[group] = &(*g_.sectors)[s];
            }
        }
        std::int32_t id = 0;
        forEachElement<sdk::InfElevator>(*g_.elevators, [&](sdk::InfElevator* e) { elevatorIds_[e] = id++; });
        if (const SecObject* obj = player(); obj && obj->sector) {
            startPos_ = obj->pos;
            startSector_ = sectorIndex(obj->sector);
        }
        if (avengerActive_) avengerLaunchPending_ = false;
        tablesBuilt_ = true;
        char text[128];
        std::snprintf(text, sizeof text, "Level tables: %zu enemies, %d elevators, %zu generators, %d sectors",
                      enemies_.size(), id, generators_.size(), *g_.sectorCount);
        Logger::instance().write(LogLevel::info, text);
        if (!farMeshes_.empty()) {
            std::size_t ridge = 0, copies = 0;
            for (const auto& mesh : farMeshes_) {
                ridge += mesh.grouped;
                copies += !mesh.grouped && mesh.lift > kCopyLift;
            }
            std::snprintf(text, sizeof text, "Far meshes: %zu (%zu ridge pieces, %zu ground copies)",
                          farMeshes_.size(), ridge, copies);
            Logger::instance().write(LogLevel::info, text);
        }
    }

    // The object is going away: drop every reference to it.
    void forget(SecObject* obj) {
        if (const auto shot = pending_.find(obj); shot != pending_.end()) {
            publishShot(shot->second); // the logic is still valid here
            pending_.erase(shot);
        }
        corpseTimes_.erase(obj);
        owners_.erase(obj);
        levelWeapons_.erase(obj);
        if (const auto found = enemyByObject_.find(obj); found != enemyByObject_.end()) {
            Enemy& enemy = enemies_[found->second];
            enemy.lastPos = toNet(obj->pos);
            enemy.lastSector = sectorIndex(obj->sector);
            enemy.obj = nullptr;
            enemy.actor = nullptr;
            enemyByObject_.erase(found);
        }
        std::erase_if(generators_, [obj](const Generator& g) { return g.obj == obj; });
        std::erase_if(remotes_, [obj](const auto& entry) { return entry.second.obj == obj; });
    }

    void publishShot(const PendingShot& shot) {
        // Read after the shooter set it up: velocity at +0x60, +0x64, +0x68.
        const double x = projField(shot.proj, 0x60), y = projField(shot.proj, 0x64), z = projField(shot.proj, 0x68);
        const double length = std::sqrt(x * x + y * y + z * z);
        ProjectileDesc desc;
        desc.projType = shot.type;
        desc.pos = shot.pos;
        if (length > 0) {
            desc.dir = {static_cast<fixed16_16>(x / length * kOne), static_cast<fixed16_16>(y / length * kOne),
                        static_cast<fixed16_16>(z / length * kOne)};
            desc.speed = static_cast<fixed16_16>(std::min(length, 2147000000.0));
        }
        desc.damage = wholeUnits(shot.proj->damage);
        events_.emplace_back(desc);
    }

    // ---- ticks -------------------------------------------------------------
    void mainTick() {
        if (tickBusy_.exchange(true)) return;
        if (onTick_) onTick_(context_);
        if (automapReady_) publishAutomap();
        tickBusy_ = false;
    }

    void gameTick() {
        if (loading_ || installed_.empty() || !*g_.playerObject || *g_.gameMode != 1) return;
        if (tickBusy_.exchange(true)) return;
        gameThread_ = GetCurrentThreadId();
        // Hooked into an already running mission. Enemy ids may then differ between
        // peers (some may be dead already); the next level load fixes that.
        if (!tablesBuilt_) {
            ++levelInstance_;
            buildLevel(true);
        }
        if (levelReady()) {
            const bool park = client();
            if (park != generatorsParked_) {
                for (auto& generator : generators_) {
                    if (park) generator.saved = std::exchange(*generator.remaining, 0);
                    else *generator.remaining = generator.saved;
                }
                generatorsParked_ = park;
            }
            trackCheckpoints();
            fadeCorpses();
            cullFarMeshes();
            walkThroughPain();
            if (!client()) {
                checkClearGate();
                capFlyers();
                driveHunters();
            }
            for (const auto& action : std::exchange(deferred_, {})) action();
            for (const auto& [obj, shot] : pending_) publishShot(shot);
            pending_.clear();
            if (pendingWeapon_ >= 0) f_.playerRequestWeapon(std::exchange(pendingWeapon_, -1));
            if (const int req = pendingAutomapOpen_.exchange(-1, std::memory_order_acq_rel);
                req >= 0 && automapReady_ && exactBuild_) {
                const bool wantOpen = (req != 0);
                if ((*g_.automapActive != 0) != wantOpen) {
                    reinterpret_cast<void (*)()>(base_ + 0xA4160u)();
                }
                const auto z = pendingAutomapZoom_.exchange(0, std::memory_order_acq_rel);
                if (z > 0) *g_.mapZoom = std::clamp(z, 0x666, 0x200000);
            }
            if (events_.size() > 1024) events_.clear(); // nobody is draining
        }
        if (onTick_) onTick_(context_);
        publishAutomap();
        gameThread_ = 0;
        tickBusy_ = false;
        // The mission-fail branch is inline in PlayerTask; hide the keys that reach it.
        if (rules_ && rules_->doomRespawn && !loading_ && *g_.playerDead) *g_.inputBits &= ~kInputRespawn;
    }

    // ---- detours -----------------------------------------------------------
    static std::uint64_t hookKexGameTick(void* self) {
        auto& b = *g_bridge;
        b.mainThread_ = GetCurrentThreadId();
        if (!b.installed_.empty() && !b.loading_) {
            if (b.closeMenusPending_.exchange(false, std::memory_order_acq_rel)) b.closeMenus();
            if (b.f_.voiceLanguageCode && b.menuLaunchReady_ &&
                (*b.g_.inTitle || *b.g_.menuCurrent || *b.g_.menuNext)) {
                setGameLanguage(languageFromCode(b.f_.voiceLanguageCode()));
            }
            if (*b.g_.gameMode != 1) b.ensureMenuButton();
            b.syncPauseMenu();
            if (b.openMainMenuPending_.exchange(false, std::memory_order_acq_rel) && b.exactBuild_ &&
                *b.g_.gameMode != 1) {
                using OpenPanel_t = void (*)(std::int32_t);
                auto openPanel = reinterpret_cast<OpenPanel_t>(b.base_ + kMenuOpenPanelRva);
                openPanel(sdk::menu::kMainMenuPanelId);
            }
            // Back on the title screen with no launch pending: a request was abandoned.
            if (b.menuLaunchReady_ && *b.g_.inTitle && !*b.g_.menuStartLevel) {
                if (b.skipsArmed_ && !b.cutsceneId_) b.restoreSkips();
                b.endingPending_ = false;
                if (b.avengerActive_ && !b.avengerLaunchPending_ && *b.g_.gameMode != 1) b.setAvengerSlot(false);
            }
            // In co-op, opening the native Esc pause menu or a prompt must NOT pause the world
            // simulation (host doors, switches, elevators, enemies, peer sync) or pause audio.
            // Keep g_paused = 0 so the game thread runs live, while hookPlayerReadInput gates local controls.
            const bool pdaOpen = b.g_.pdaActive && *b.g_.pdaActive != 0;
            const bool nativeMenuOpen = (b.menuLaunchReady_ && (*b.g_.menuCurrent || *b.g_.menuNext)) ||
                                        (b.g_.promptCount && *b.g_.promptCount != 0);
            const bool keepLive = b.inSession() && *b.g_.gameMode == 1 && !pdaOpen && nativeMenuOpen;
            b.coopPauseMenuOpen_.store(keepLive, std::memory_order_release);
            if (keepLive && *b.g_.paused != 0 && !b.frozeGame_) {
                *b.g_.paused = 0;
            }
            // Waiting for a host that went quiet: hold the mission still, then let it run again.
            if (b.networkFreeze_.load(std::memory_order_acquire) && *b.g_.gameMode == 1 && *b.g_.playerObject) {
                if (!*b.g_.paused) {
                    *b.g_.paused = 1;
                    b.frozeGame_ = true;
                }
            } else if (b.frozeGame_) {
                b.frozeGame_ = false;
                if (*b.g_.gameMode == 1) *b.g_.paused = 0;
            }
        } else {
            b.coopPauseMenuOpen_.store(false, std::memory_order_release);
        }
        // Menus, briefings and pause only: the game thread never ticks us there.
        if (!b.installed_.empty() && !b.loading_ &&
            (*b.g_.gameMode != 1 || *b.g_.paused || !*b.g_.playerObject)) {
            b.mainTick();
        }
        return b.f_.kexGameTick(self);
    }

    static bool hookCvarBool(const void* cvar, std::uint32_t slot) {
        auto& b = *g_bridge;
        const auto caller = DF_RETURN_ADDRESS() - b.base_;
        // Only the two reads in the native completion task participate in the co-op vote.
        if ((caller == kAutoEndMissionCheck || caller == kAutoEndMissionRecheck) && b.inSession()) return false;
        return b.f_.cvarBool(cvar, slot);
    }

    // Publishes what is on screen while one cutscene or the credits play.
    void watching(std::uint16_t id) {
        skipRequested_ = false;
        skipGranted_ = false;
        cutsceneId_ = id;
    }

    void showCutscene(std::uint32_t id, std::uint64_t credits, std::uint64_t extra) {
        watching(*g_.cutscenes ? static_cast<std::uint16_t>(id) : 0);
        f_.playCutscene(id, credits, extra);
        watching(0);
    }

    // A cached sound whose archive is gone has a null name: report it as missing instead of letting
    // the game's sscanf abort the process (the load code already handles a missing file).
    static void* hookOpenCachedFile(const char* name) {
        if (!name) return nullptr;
        return g_bridge->f_.openCachedFile(name);
    }

    static void hookPlayCutscene(std::uint32_t id, std::uint64_t credits, std::uint64_t extra) {
        auto& b = *g_bridge;
        if (!b.endingPending_.load()) {
            b.showCutscene(id, credits, extra);
            return;
        }
        // Whatever the sequence was about to show, play Arc Hammer's ending and leave.
        b.endingRunning_ = true;
        b.endingPending_ = false;
        b.showCutscene(kArcHammerOutro, 0, 0);
        b.showCutscene(kCredits, 1, 0);
        *b.g_.abortToMenu = 1;
        b.endingRunning_ = false;
    }

    static void hookPlayCredits(std::uint64_t video, std::uint64_t type) {
        auto& b = *g_bridge;
        const auto outer = b.cutsceneId_.load();
        if (outer) b.watching(static_cast<std::uint16_t>(outer | kCreditsScreen));
        b.f_.playCredits(video, type);
        if (outer) b.watching(outer);
    }

    // In co-op a skip button is a vote: take the engine's flag back until everyone agrees.
    bool voteOnSkip(std::uintptr_t flagRva, bool handled) {
        auto& flag = *reinterpret_cast<std::uint8_t*>(base_ + flagRva);
        if (!cutsceneVoting_ || skipGranted_ || !cutsceneId_ || !flag) return handled;
        skipRequested_ = true;
        flag = 0;
        return false;
    }

    static bool hookMovieInput(const void* event) {
        auto& b = *g_bridge;
        return b.voteOnSkip(kMovieSkipRva, b.f_.movieInput(event));
    }

    static bool hookCreditsInput(const void* event) {
        auto& b = *g_bridge;
        return b.voteOnSkip(kCreditsSkipRva, b.f_.creditsInput(event));
    }

    static void hookHudMessage(std::int32_t id) {
        auto& b = *g_bridge;
        if ((id == kGoalsCompleteMessage || id == kOpenMenuToFinishMessage) && b.inSession()) return;
        b.f_.hudMessage(id);
    }

    static void hookRegisterWaxCell(const char* key, const char* path, const sdk::Wax* wax, sdk::WaxCell* cell) {
        auto& b = *g_bridge;
        if (!activeWaxTint) return b.f_.registerWaxCell(key, path, wax, cell);
        const auto& tint = *activeWaxTint;
        char variantKey[1100];
        std::snprintf(variantKey, sizeof variantKey, "dfcoop_%02X%02X%02X_%016llX_%016llX_%s",
                      unsigned(tint.color[0]), unsigned(tint.color[1]), unsigned(tint.color[2]),
                      static_cast<unsigned long long>(tint.paletteHash),
                      static_cast<unsigned long long>(tint.character), key);
        b.f_.registerWaxCell(variantKey, path, wax, cell);
    }

    static void hookDecodeWaxCell(sprite::IndexedImage* image, const sdk::Wax* wax, const sdk::WaxCell* cell) {
        g_bridge->f_.decodeWaxCell(image, wax, cell);
        if (!activeWaxTint || !image->pixels || image->width <= 0 || image->height <= 0) return;
        const auto count = std::size_t(image->width) * image->height;
        if (count > image->size) return;
        for (std::size_t i = 0; i < count; ++i) image->pixels[i] = activeWaxTint->indices[image->pixels[i]];
    }

    static std::size_t hookReadGameFile(void* file, std::uint8_t* buffer, std::size_t size) {
        auto& b = *g_bridge;
        const auto caller = DF_RETURN_ADDRESS() - b.base_;
        const auto read = b.f_.readGameFile(file, buffer, size);
        if (activeWaxTint && caller == sprite::kReadHdPixelsReturn && read == size) {
            tintSpriteRgba({buffer, size}, activeWaxTint->color);
        }
        return read;
    }

    static void hookAudioPauseAll() {
        auto& b = *g_bridge;
        if (!b.installed_.empty() && !b.loading_ && b.inSession() && *b.g_.gameMode == 1) {
            b.skippedAudioPauses_.fetch_add(1, std::memory_order_acq_rel);
            return;
        }
        b.f_.audioPauseAll();
    }

    static std::filesystem::path gameDirectory() {
        wchar_t path[MAX_PATH]{};
        const auto len = GetModuleFileNameW(nullptr, path, MAX_PATH);
        if (len == 0 || len >= MAX_PATH) return {};
        return std::filesystem::path(path).parent_path();
    }

    // Uploads the logo/ship-free starfield background once through KEX's renderer-agnostic RHI
    // (works in both DirectX 11 and Vulkan, using the exact same pixels as the Multiplayer UI).
    void* ensureCleanTitleRhi(std::byte* origTex) {
        void* rhi = g_.rhi ? *g_.rhi : nullptr;
        if (!rhi || !origTex) return nullptr;
        if (cleanTitleRhi_ && cleanTitleRhiOwner_ == rhi) return cleanTitleRhi_;
        if (cleanTitleRhiFailed_ && cleanTitleRhiOwner_ == rhi) return nullptr;

        cleanTitleRhiOwner_ = rhi;
        cleanTitleRhi_ = nullptr;
        cleanTitleRhiFailed_ = true;

        const auto origFormat = *reinterpret_cast<const std::uint32_t*>(origTex + 0x4C);
        if (origFormat != 1u && origFormat != 0u) {
            Logger::instance().write(LogLevel::warning,
                "Unexpected TitleScreen texture format (" + std::to_string(origFormat) + "); keeping native background");
            return nullptr;
        }

        const auto img = ui::loadCleanTitleRgba(gameDirectory());
        if (!img.valid()) {
            Logger::instance().write(LogLevel::warning, "Could not build clean menu background from DarkEX.kpf");
            return nullptr;
        }

        std::vector<std::uint8_t> rgb;
        const void* pixelData = img.pixels.data();
        if (origFormat == 0u) {
            const std::size_t count = std::size_t(img.width) * std::size_t(img.height);
            rgb.resize(count * 3);
            for (std::size_t i = 0; i < count; ++i) {
                rgb[i * 3 + 0] = img.pixels[i * 4 + 0];
                rgb[i * 3 + 1] = img.pixels[i * 4 + 1];
                rgb[i * 3 + 2] = img.pixels[i * 4 + 2];
            }
            pixelData = rgb.data();
        }

        using GetSamplerFn = void* (*)(void* rhi, const void* samplerDesc);
        using CreateTextureFn = void* (*)(
            void* rhi, const void* data, std::uint32_t type, void* sampler,
            std::uint32_t format, std::uint32_t flags,
            std::uint32_t width, std::uint32_t height,
            std::uint32_t depth, std::uint32_t samples,
            std::uint32_t mipLevels, std::uint32_t arrayLayers);

        auto* vtbl = *reinterpret_cast<void***>(rhi);
        const auto getSampler = reinterpret_cast<GetSamplerFn>(vtbl[0x60 / sizeof(void*)]);
        const auto createTexture = reinterpret_cast<CreateTextureFn>(vtbl[0x58 / sizeof(void*)]);
        void* sampler = getSampler(rhi, origTex + 0x40);
        void* created = createTexture(rhi, pixelData, 2u, sampler, origFormat, 0u,
                                      img.width, img.height, 1u, 1u, 1u, 1u);
        if (!created) {
            Logger::instance().write(LogLevel::warning, "KEX RHI CreateTexture failed for clean menu background");
            return nullptr;
        }
        InterlockedIncrement(reinterpret_cast<volatile LONG*>(static_cast<std::byte*>(created) + 8));
        cleanTitleRhi_ = created;
        cleanTitleRhiFailed_ = false;
        Logger::instance().write(LogLevel::info,
            "Clean menu background uploaded (" + std::to_string(img.width) + "x" +
            std::to_string(img.height) + ", fmt " + std::to_string(origFormat) + ")");
        return cleanTitleRhi_;
    }

    static void hookTitleDraw() {
        auto& b = *g_bridge;
        if (b.installed_.empty() || !b.titleBgReady_ || !b.g_.titleTexture || !*b.g_.titleTexture) {
            b.f_.titleDraw();
            return;
        }
        // Keep the untouched original TitleScreen.png (with logo and Moldy Crow) on the initial
        // "Press any key" screen; swap to the clean starfield background on every menu panel.
        const bool inMenu = (b.g_.promptCount && *b.g_.promptCount != 0) ||
                            (b.g_.menuCurrent && *b.g_.menuCurrent != nullptr) ||
                            (b.g_.menuNext && *b.g_.menuNext != nullptr);
        if (!inMenu) {
            b.f_.titleDraw();
            return;
        }
        auto* tex = *b.g_.titleTexture;
        void* cleanRhi = b.ensureCleanTitleRhi(tex);
        if (!cleanRhi) {
            b.f_.titleDraw();
            return;
        }
        auto** rhiSlot = reinterpret_cast<void**>(tex + 0x30);
        void* origRhi = *rhiSlot;
        *rhiSlot = cleanRhi;
        b.f_.titleDraw();
        *rhiSlot = origRhi;
    }

    static void hookAudioResumeAll() {
        auto& b = *g_bridge;
        int cur = b.skippedAudioPauses_.load(std::memory_order_acquire);
        while (cur > 0) {
            if (b.skippedAudioPauses_.compare_exchange_weak(cur, cur - 1, std::memory_order_acq_rel)) {
                return;
            }
        }
        b.f_.audioResumeAll();
    }

    void setYawForTest(double degrees) override {
        testYaw_ = static_cast<int>(std::lround(std::fmod(std::fmod(degrees, 360.0) + 360.0, 360.0) * sdk::kAngleFull / 360));
    }

    void setPitchForTest(int degrees) override {
        testPitch_ = std::clamp(degrees, -90, 90) * sdk::kAngleFull / 360;
    }

    void setGodForTest(bool on) override { testGod_.store(on); }

    void setWalkForTest(bool forward, bool jump, bool run) override {
        testMovement_.store((forward ? 1u << sdk::InputBit::kForward : 0u) |
                            (jump ? 1u << sdk::InputBit::kJump : 0u) |
                            (run ? 1u << sdk::InputBit::kRun : 0u));
    }

    static void hookPlayerReadInput() {
        auto& b = *g_bridge;
        if (!b.installed_.empty() && !b.loading_ && b.coopPauseMenuOpen_.load(std::memory_order_acquire) &&
            b.g_.playerFrozen) {
            // Suppress local movement/shooting/use while navigating the Esc pause menu in live co-op,
            // without touching g_paused (so the game thread & INF world events keep ticking uninterrupted).
            const std::uint8_t prev = *b.g_.playerFrozen;
            *b.g_.playerFrozen = 1;
            if (b.g_.inputBits) *b.g_.inputBits = 0;
            b.f_.playerReadInput();
            *b.g_.playerFrozen = prev;
            return;
        }
        if (const int yaw = b.testYaw_.exchange(-1); yaw >= 0 && b.levelReady()) {
            *b.g_.playerYaw = static_cast<sdk::angle14_t>(yaw);
            b.player()->yaw = *b.g_.playerYaw;
        }
        if (const int pitch = b.testPitch_.exchange(kNoTestPitch); pitch != kNoTestPitch && b.levelReady())
            *b.g_.playerPitch = pitch;
        // QA "god": the respawn protection, renewed every frame (frame-time runs with enemies).
        if (b.testGod_.load() && b.levelReady() && b.g_.invulnUntilTick)
            *b.g_.invulnUntilTick = *b.g_.curTick + 0x1B0;
        const auto movement = b.testMovement_.load();
        if (movement || b.previousTestMovement_) {
            *b.g_.inputBits = (*b.g_.inputBits & ~b.previousTestMovement_) | movement;
            b.previousTestMovement_ = movement;
        }
        b.f_.playerReadInput();
    }

    // Z of the solid wall a retracting walkway goes into.
    static std::optional<fixed16_16> trackWall(const RSector* deck) {
        if (!deck || !(deck->flags2 & kSectorRetractingDeck) ||
            deck->wallCount != 4 || !deck->walls) return std::nullopt;
        const auto* track = deck->walls[0].nextSector;
        for (int i = 0; track && i < track->wallCount; ++i) {
            const auto& wall = track->walls[i];
            if (!wall.nextSector && wall.w0 && wall.w1 && wall.w0->z == wall.w1->z && wall.w0->x > wall.w1->x)
                return wall.w0->z;
        }
        return std::nullopt;
    }

    // The engine can only slide such a sector whole. Past the wall there is nothing to draw, so
    // hold its back edge, and the hole it fills in its track, where the level put them. The mesh
    // follows the nose: the engine stops carrying it once its centre is behind the wall. All
    // the way in, the walkway collides like the empty track around it, so nobody stands on
    // what is left.
    void holdDecksAtWall() {
        for (const auto& [vertex, z] : deckBacks_) vertex->z = z;
        for (const auto& deck : decks_) {
            const bool home = deck.nose->z - deck.wall <= kOne;
            deck.sector->secondHeight = home ? 0 : deck.height;
            std::copy_n(home ? deck.track->colHeights : deck.colHeights.data(), 4, deck.sector->colHeights);
            // All the way in, the mesh tucks a bit further, so not even its front edge shows.
            if (deck.mesh) deck.mesh->pos.z = deck.nose->z + deck.offset - (home ? 2 * kOne : 0);
            // The engine only looks for the floor again when the player moves: nudge a rider
            // who is standing still, or they would hang in the air against the wall.
            if (deck.sector->secondHeight == 0)
                if (auto* rider = player(); rider && rider->sector == deck.sector) *g_.velZ = kOne;
        }
    }

    void rememberDeck(RSector& deck) {
        const auto wallZ = trackWall(&deck);
        if (!wallZ || deck.secondHeight >= 0) return;
        for (int i = 0; i < deck.wallCount; ++i) {
            const auto& wall = deck.walls[i];
            if (wall.w0->z != wall.w1->z || !wall.mirrorWall) continue;
            if (wall.w0->x < wall.w1->x) {
                RetractingDeck entry{&deck, deck.walls[0].nextSector, nullptr, wall.w0, *wallZ,
                                     deck.secondHeight, 0, std::to_array(deck.colHeights)};
                for (int k = 0; deck.objectList && k < deck.objectCapacity; ++k)
                    if (auto* obj = deck.objectList[k]; obj && isDeck(*obj)) {
                        entry.mesh = obj;
                        entry.offset = obj->pos.z - wall.w0->z;
                    }
                decks_.push_back(entry);
                continue;
            }
            for (auto* vertex : {wall.w0, wall.w1, wall.mirrorWall->w0, wall.mirrorWall->w1})
                deckBacks_.emplace_back(vertex, vertex->z);
        }
    }

    // The walkway carries its rider even through that wall. Leave them on the lip still outside.
    static void stopAtTrackWall(SecObject* rider) {
        if (const auto z = trackWall(rider ? rider->sector : nullptr))
            rider->pos.z = std::max(rider->pos.z, *z + kPlayerRadius);
    }

    static void hookPlayerUpdateMovement() {
        auto& b = *g_bridge;
        const auto* before = b.levelReady() ? b.player() : nullptr;
        const auto origin = before ? before->pos : sdk::Vec3Fx{};
        b.holdDecksAtWall();
        b.f_.playerUpdateMovement();
        auto* after = b.levelReady() ? b.player() : nullptr;
        stopAtTrackWall(after);
        const bool moved = before && before == after &&
            (std::abs(std::int64_t(after->pos.x) - origin.x) +
             std::abs(std::int64_t(after->pos.z) - origin.z) > kOne / 256);
        b.movedHorizontally_.store(moved, std::memory_order_relaxed);
        b.gameTick();
    }

    static std::uint64_t hookLevelLoad(const char* name, void* unused) {
        auto& b = *g_bridge;
        b.loading_ = true;
        {
            while (b.tickBusy_.exchange(true)) SwitchToThread();
            b.clearLevel();
            b.tickBusy_ = false;
        }
        const auto result = b.f_.levelLoad(name, unused);
        // Before the mission task reads g_skipBriefing again, even if the load failed.
        const bool startingKit = b.startingKit_;
        b.restoreSkips();
        if (!b.installed_.empty() && (result & 0xFF)) {
            while (b.tickBusy_.exchange(true)) SwitchToThread();
            ++b.levelInstance_;
            b.buildLevel(true, name);
            if (startingKit) b.grantStartingKit();
            b.tickBusy_ = false;
        }
        b.loading_ = false;
        return result;
    }

    static void hookMissionCleanup() {
        auto& b = *g_bridge;
        b.loading_ = true;
        {
            while (b.tickBusy_.exchange(true)) SwitchToThread();
            b.clearLevel(); // before the level allocator is released
            b.tickBusy_ = false;
        }
        b.f_.missionCleanup();
        b.loading_ = false;
    }

    static void hookSectorSendMessage(RSector* sector, std::int32_t msg, SecObject* entity, std::uint32_t event) {
        auto& b = *g_bridge;
        if (b.capturing() && entity && entity == b.player() && sector && linksListen(sector->infLink, event)) {
            const auto index = b.sectorIndex(sector);
            if (index >= 0) b.events_.emplace_back(InfEvent{0, 0, index, -1, 0, msg, static_cast<std::int32_t>(event)});
        }
        b.f_.sectorSendMessage(sector, msg, entity, event);
    }

    static void hookWallSendMessage(RWall* wall, std::int32_t msg, SecObject* entity, std::uint32_t event) {
        auto& b = *g_bridge;
        if (b.capturing() && entity && entity == b.player() && wall && linksListen(wall->infLink, event)) {
            const auto index = b.sectorIndex(wall->sector);
            if (index >= 0 && wall->sector->walls) {
                const auto wallIndex = static_cast<std::int32_t>(wall - wall->sector->walls);
                if (wallIndex >= 0 && wallIndex < wall->sector->wallCount) {
                    b.events_.emplace_back(InfEvent{0, 1, index, wallIndex, 0, msg, static_cast<std::int32_t>(event)});
                }
            }
        }
        b.f_.wallSendMessage(wall, msg, entity, event);
    }

    static void hookMissionGoalComplete(void* unused, std::int32_t group, std::int32_t index) {
        auto& b = *g_bridge;
        const bool valid = group >= 0 && group < 2 && index >= 0 && index < 10;
        if (valid && b.capturing() && !b.g_.goals[group * 10 + index]) {
            b.events_.emplace_back(net::ItemKeyGoalEvent{0, net::ItemKind::Goal, group * 10 + index, -1, -1});
        }
        b.f_.missionGoalComplete(unused, group, index);
    }

    static void hookObjectSendMessage(SecObject* obj, std::int32_t msg, void* localFunc) {
        auto& b = *g_bridge;
        if (!obj) return b.f_.objectSendMessage(obj, msg, localFunc);
        // A swapped AI call can hit the real player: its task must see the real globals.
        if (b.swappedPlayer_ && obj == b.swappedPlayer_) {
            b.restoreSwap();
            hookObjectSendMessage(obj, msg, localFunc);
            b.applySwap(); // re-saves, so a death during this call survives
            return;
        }
        if (!b.capturing()) return b.f_.objectSendMessage(obj, msg, localFunc);
        if (msg == sdk::Msg::kPickup) return b.pickup(obj, localFunc);
        if (msg == sdk::Msg::kProjectileDamage || msg == sdk::Msg::kExplosion || msg == sdk::Msg::kInstantKill) {
            if (b.damageMessage(obj, msg)) return;
        }
        b.f_.objectSendMessage(obj, msg, localFunc);
    }

    // Returns true when the engine must not apply this damage.
    bool damageMessage(SecObject* victim, std::int32_t msg) {
        int owner = kOwnerNone;
        fixed16_16 amount = 0;
        if (msg == sdk::Msg::kProjectileDamage) {
            const auto* proj = reinterpret_cast<const sdk::ProjectileLogic*>(*g_.msgEntity);
            owner = projectileOwner(proj);
            if (proj) amount = proj->damage;
        } else if (msg == sdk::Msg::kExplosion) {
            owner = explosionOwner();
            amount = *g_.msgArg1;
        }
        const bool teammate = owner >= 0;
        if (victim == player()) {
            if (client()) return teammate || owner == kOwnerEnemy; // the host sends it
            return teammate && !rules_->friendlyFire;
        }
        if (const Remote* remote = remoteFor(victim)) {
            // Environment damage and self splash are simulated on the victim's machine.
            if (host() && amount > 0 && owner != kOwnerNone && owner != remote->playerId &&
                (owner == kOwnerEnemy || rules_->friendlyFire)) {
                const std::uint8_t attacker = owner == kOwnerEnemy ? net::kNoPlayer :
                    owner == kOwnerSelf ? net::kHostId : static_cast<std::uint8_t>(owner);
                events_.emplace_back(net::PlayerCombatEvent{remote->playerId, attacker, wholeUnits(amount), false, {}, -1});
            }
            return true; // proxies have no logic to deliver to
        }
        if (const auto found = enemyByObject_.find(victim); found != enemyByObject_.end()) {
            if (client()) {
                if (owner == kOwnerSelf && amount > 0) {
                    events_.emplace_back(net::EnemyDamageEvent{0, static_cast<std::uint8_t>(std::clamp(*g_.curWeapon, 0, 255)),
                        found->second, wholeUnits(amount), toNet(victim->pos), false});
                }
                return true;
            }
            return teammate; // the shooter reports it
        }
        return false;
    }

    void pickup(SecObject* obj, void* localFunc) {
        const auto* item = *g_.msgEntity == player() && !*g_.playerDead ? itemLogic(obj) : nullptr;
        if (!item) return f_.objectSendMessage(obj, sdk::Msg::kPickup, localFunc);
        if (rules_->weaponStay && item->category == sdk::ItemCategory::Weapon && levelWeapons_.contains(obj) &&
            item->flag && item->value) {
            // Doom style: take it once, leave it in the world for everyone else.
            if (!*item->flag) {
                *item->flag = 1;
                *item->value = std::clamp(*item->value + item->amount, 0, std::max(item->maxValue, 0));
                pendingWeapon_ = item->weaponId;
                f_.hudMessage(item->msgId);
            }
            return;
        }
        const auto id = static_cast<std::int32_t>(item->itemId);
        const std::uint8_t* key = keyByte(id);
        const bool had = key && *key;
        f_.objectSendMessage(obj, sdk::Msg::kPickup, localFunc); // may free the item
        if (rules_->sharedKeys && key && !had && *key) {
            events_.emplace_back(net::ItemKeyGoalEvent{0, net::ItemKind::Key, id, -1, -1});
        }
    }

    static void hookObjectFree(SecObject* obj) {
        auto& b = *g_bridge;
        if (obj && !b.loading_) b.forget(obj);
        b.f_.objectFree(obj);
    }

    static sdk::ProjectileLogic* hookProjectileCreate(std::uint32_t type, RSector* sector, std::int32_t x,
                                                      std::int32_t y, std::int32_t z, SecObject* source) {
        auto& b = *g_bridge;
        auto* proj = b.f_.projectileCreate(type, sector, x, y, z, source);
        if (!proj || !proj->logic.obj || !b.capturing()) return proj;
        const bool own = source && source == b.player();
        const bool enemy = !own && b.enemyByObject_.contains(source);
        if (own) b.owners_[proj->logic.obj] = kOwnerSelf;
        if (enemy) b.owners_[proj->logic.obj] = kOwnerEnemy;
        if (!own && b.client()) proj->damage = 0; // suppressed AI that still fires
        // Punches (type 0) are replicated by their hit effect instead.
        if (type != 0 && type < kProjectileTypes && (own || (enemy && b.host()))) {
            b.pending_[proj->logic.obj] = {proj, static_cast<std::uint8_t>(type), {x, y, z}};
        }
        return proj;
    }

    static void hookEffectSpawn(std::int32_t type, RSector* sector, std::int32_t x, std::int32_t y, std::int32_t z,
                                SecObject* exclude) {
        auto& b = *g_bridge;
        if (type >= 0 && type < kEffectTypes && sector && b.capturing()) {
            int owner = kOwnerNone;
            for (const auto& [obj, who] : b.owners_) {
                if (obj->pos.x == x && obj->pos.z == z) owner = who;
            }
            if (exclude && exclude == b.player()) {
                owner = kOwnerSelf;
                b.events_.emplace_back(net::ExplosionEvent{0, static_cast<std::uint8_t>(type), {x, y, z}, b.sectorIndex(sector)});
            }
            if (owner != kOwnerNone) b.rememberEffect(x, z, owner);
        }
        b.f_.effectSpawn(type, sector, x, y, z, exclude);
    }

    static void hookPlayerApplyDamage(std::int32_t healthDamage, std::int32_t shieldDamage, bool playSound) {
        const auto caller = DF_RETURN_ADDRESS();
        auto& b = *g_bridge;
        if (b.swappedPlayer_) { // melee aimed at a remote player
            const auto amount = wholeUnits(static_cast<fixed16_16>(std::min<std::int64_t>(
                std::int64_t(healthDamage) + shieldDamage, 1000 * kOne)));
            if (amount) b.events_.emplace_back(net::PlayerCombatEvent{b.swappedId_, net::kNoPlayer, amount, false, {}, -1});
            return;
        }
        if (!b.suppress_ && b.client()) {
            const bool ownCode = caller - b.playerTaskStart_ < kPlayerTaskSize ||
                                 caller - b.movementStart_ < kPlayerMovementSize;
            if (!ownCode) return; // local enemy melee; the host decides those hits
        }
        b.f_.playerApplyDamage(healthDamage, shieldDamage, playSound);
    }

    static void hookRespawnFromMenu() {
        auto& b = *g_bridge;
        RSector* sector = b.levelReady() ? b.sectorAt(b.startSector_) : nullptr;
        if (!b.rules_ || !b.rules_->doomRespawn || !sector) return b.f_.respawnFromMenu();
        // Force the checkpoint branch (never mission fail) so the engine closes its menu.
        const auto ledge = pitRespawn(b.levelReady() ? b.player() : nullptr, b.localCheckpoint_);
        sdk::SafeSpot spot{sector, b.startPos_.x, b.startPos_.z, *b.g_.playerYaw};
        auto* previous = std::exchange(*b.g_.safeSpot, &spot);
        const auto lives = *b.g_.lives;
        if (!lives) *b.g_.lives = 1;
        {
            Suppress guard(b);
            b.f_.respawnFromMenu();
        }
        *b.g_.lives = lives;
        *b.g_.safeSpot = previous;
        b.revive();
        if (ledge) {
            auto pos = toFx(ledge->pos);
            if (RSector* target = b.findSector(pos, ledge->sectorId)) {
                Suppress guard(b);
                b.f_.playerResetMotion();
                SecObject* obj = b.player();
                b.applyCheckpointSpot(target, pos, obj, "Checkpoint respawn (menu)");
                obj->pos = pos;
                *b.g_.playerYPos = pos.y;
                b.f_.playerSetSector(target);
            }
        }
    }

    static std::int32_t hookActorAttack(sdk::ActorModule* module, void* moveModule) {
        auto& b = *g_bridge;
        if (b.client() && b.levelReady() && *b.g_.msg == sdk::Msg::kRun) return static_cast<std::int32_t>(*b.g_.curTick + 145);
        TargetSwap swap(b, module ? module->obj : nullptr);
        return b.f_.actorAttack(module, moveModule);
    }

    static std::int32_t hookActorAttack2(sdk::ActorModule* module, void* moveModule) {
        auto& b = *g_bridge;
        if (b.client() && b.levelReady() && *b.g_.msg == sdk::Msg::kRun) return static_cast<std::int32_t>(*b.g_.curTick + 145);
        TargetSwap swap(b, module ? module->obj : nullptr);
        return b.f_.actorAttack2(module, moveModule);
    }

    static std::uint64_t hookActorIsPlayerVisible(SecObject* obj, void* arg2, std::int16_t fov, std::int32_t dist) {
        auto& b = *g_bridge;
        if (b.client() && b.levelReady()) return 0; // keeps sleeping actors and turrets idle
        // Only generic actors: other readers aim with globals outside this call.
        const auto found = b.enemyByObject_.find(obj);
        const bool actor = found != b.enemyByObject_.end() && b.enemies_[found->second].actor;
        TargetSwap swap(b, actor ? obj : nullptr);
        return b.f_.actorIsPlayerVisible(obj, arg2, fov, dist);
    }

    static double clipScaleX(const Globals& g) {
        const auto fx = static_cast<fixed16_16>((*g.clipXSlope0 + *g.clipXSlope1) * 65536.0f);
        return static_cast<double>(fx) / 65536.0;
    }

    // Far meshes (the mountain) overhang their home sector on purpose: cutting them by its
    // walls dropped whole triangles for a single yaw, and cost a wall loop per triangle.
    static void* hookClipToWalls(RSector* sector, void* polygon) {
        if (sector && (sector->flags2 & kSectorFarMeshes)) return polygon;
        return g_bridge->f_.clipToWalls(sector, polygon);
    }

    // The engine lists the visible openings of a sector in an array of 40 on its stack and checks
    // the count only afterwards: the 42nd overwrites saved registers and the 50th the return
    // address. A sector adds all of its openings before the next one starts, so a cursor that does
    // not follow on from the last one is the start of another list.
    static void hookAddOpening(void* segment, float y0, float dy0, float y1, float dy1,
                               std::int32_t x, std::int32_t length) {
        auto& b = *g_bridge;
        void** cursor{};
        std::memcpy(&cursor, reinterpret_cast<const void*>(b.base_ + kOpeningCursorRva), sizeof cursor);
        if (cursor != b.openingsEnd_) b.openingsStart_ = cursor;
        b.openingsEnd_ = cursor;
        if (cursor - b.openingsStart_ >= kMaxOpenings) return;
        b.f_.addOpening(segment, y0, dy0, y1, dy1, x, length);
        ++b.openingsEnd_;
    }

    static void hookDrawSprite(const sdk::WaxFrame* frame, SecObject* obj) {
        const auto draw = g_bridge->f_.drawSprite;
        // OFFSCREEN also marks playable aprons. Leave actors and pickups there alone.
        if (!frame || frame->heightWS < 64 * kOne || obj->type != sdk::ObjType::Sprite || !obj->sector ||
            (obj->sector->flags2 & (kSectorOffscreen | kSectorFarMeshes)) != kSectorOffscreen)
            return draw(frame, obj);

        sdk::Vec3Fx view{};
        std::memcpy(&view, reinterpret_cast<const std::byte*>(obj) + 0x30, sizeof view);
        if (view.z < kOne) return draw(frame, obj);

        // KEX projects both ends with floor(2^32 / z) in 16.16. At trench distances
        // a single reciprocal step can jump across the last visible sprite columns.
        // Compensate on a local frame, preserving native depth and portal clipping.
        constexpr auto one = std::int64_t{1} << 32;
        const auto truncated = one / view.z;
        const double scale = double(one) / (truncated * view.z);
        auto adjusted = *frame;
        // Left = view.x - offsetX, bottom = view.y + offsetY.
        adjusted.offsetX += std::lround((frame->offsetX - double(view.x)) * (scale - 1));
        adjusted.offsetY += std::lround((frame->offsetY + double(view.y)) * (scale - 1));
        adjusted.widthWS = std::lround(frame->widthWS * scale);
        adjusted.heightWS = std::lround(frame->heightWS * scale);
        draw(&adjusted, obj);
    }

    // A thin walkway is a sector with a second altitude above its floor. The engine lets enemies
    // step up to a higher one, but takes it for a ceiling as soon as it is above the player's
    // feet, so no stairs could be built that way. Compare it from the height of a step instead.
    static bool hookCollideSector(RSector* sector, std::uint8_t passWall) {
        auto& b = *g_bridge;
        auto& feet = *reinterpret_cast<fixed16_16*>(b.base_ + kCollideFeetRva);
        const auto real = feet;
        if (sector && (sector->flags2 & kSectorDeathPit) && sector->secondHeight < 0) {
            const auto deck = standHeight(*sector); // Y points down
            if (real > deck && real - deck <= kStepHeight) feet = deck;
        }
        const bool free = b.f_.collideSector(sector, passWall);
        feet = real;
        return free;
    }

    // The engine skips a 3DO in a portal window when its bounds miss the window, but it divides
    // both bounds by the depth of the near side. Left of the view centre that puts the right
    // bound too far left, so a wide mesh went missing from the very windows that show its far
    // side (a mountain peak cut by a vertical edge at some yaws). Far meshes use their real
    // footprint, which also spares the windows they do not reach.
    // The mesh of a thin walkway: it lies at the second altitude of a marked pit.
    static bool isDeck(const SecObject& obj) {
        const auto* sector = obj.sector;
        return obj.type == sdk::ObjType::Model3D && sector && (sector->flags2 & kSectorDeathPit) &&
               sector->secondHeight < 0 && obj.pos.y == standHeight(*sector);
    }

    // The engine sorts by the depth of each object's centre, so a walkway was painted over the legs
    // of anybody on its far half. It goes under them seen from above, and over them from below.
    static int hookCompareDrawn(SecObject* const* a, SecObject* const* b) {
        const bool first = isDeck(**a), second = isDeck(**b);
        if (first == second) return g_bridge->f_.compareDrawn(a, b);
        const auto& deck = first ? **a : **b;
        return (deck.viewPos.y > 0) == first ? -1 : 1;
    }

    static std::int32_t hookListSectorObjects(RSector* sector, void* unused, std::uint8_t* clipped) {
        auto& b = *g_bridge;
        const std::int32_t found = b.f_.listSectorObjects(sector, unused, clipped);
        b.wallCut_.reset();
        if (const auto wall = trackWall(sector)) {
            auto* const* drawn = reinterpret_cast<SecObject**>(b.base_ + kDrawListRva);
            for (std::int32_t i = 0; i < found; ++i)
                if (isDeck(*drawn[i])) b.wallCut_ = WallCut::of(*drawn[i], *wall, angle(*b.g_.playerYaw));
        }
        b.drawingFar_ = sector && (sector->flags2 & kSectorFarMeshes) && !b.footprints_.empty();
        if (!b.drawingFar_) return found;
        auto** list = reinterpret_cast<SecObject**>(b.base_ + kDrawListRva);
        std::int32_t count = 0;
        for (std::int32_t i = 0; i < found; ++i)
            if (!b.footprints_.contains(list[i])) list[count++] = list[i];
        for (int i = 0; sector->objectList && i < sector->objectCapacity && count < kDrawListSize; ++i) {
            auto* obj = sector->objectList[i];
            if (!obj || obj->type != sdk::ObjType::Model3D || !(obj->flags & 4)) continue;
            const auto print = b.footprints_.find(obj);
            if (print == b.footprints_.end() || !b.inWindow(*obj, print->second)) continue;
            list[count++] = obj;
            *clipped = 1;
        }
        return count;
    }

    // The part of a retracting walkway still in front of its wall, in camera space. Meshes are not
    // tested against walls, so without this the hidden part would be painted over the wall.
    struct WallCut {
        double nx, nz, d;
        static WallCut of(const SecObject& deck, fixed16_16 wallZ, std::uint16_t yaw) {
            const double radians = yaw * 2 * std::numbers::pi / sdk::kAngleFull;
            const double nx = -std::sin(radians), nz = std::cos(radians);
            return {nx, nz, double(deck.pos.z) - wallZ - nx * deck.viewPos.x - nz * deck.viewPos.z};
        }
        double inside(const sdk::Vec3Fx& v) const { return nx * v.x + nz * v.z + d; }
    };

    static std::int32_t cutAtWall(sdk::Vec3Fx* verts, sdk::Vec2Fx* uvs, fixed16_16* shades, std::int32_t count) {
        const auto& cut = g_bridge->wallCut_;
        if (!cut || count < 3 || count >= clip::kMaxClipVerts) return count;
        std::array<sdk::Vec3Fx, clip::kMaxClipVerts> v;
        std::array<sdk::Vec2Fx, clip::kMaxClipVerts> t{};
        std::array<fixed16_16, clip::kMaxClipVerts> s{};
        std::copy_n(verts, count, v.begin());
        if (uvs) std::copy_n(uvs, count, t.begin());
        if (shades) std::copy_n(shades, count, s.begin());
        std::int32_t n = 0;
        const auto put = [&](int i, int j, double k) {
            const auto mix = [k](fixed16_16 a, fixed16_16 b) { return clip::toFixedClamped(a + (double(b) - a) * k); };
            verts[n] = {mix(v[i].x, v[j].x), mix(v[i].y, v[j].y), mix(v[i].z, v[j].z)};
            if (uvs) uvs[n] = {mix(t[i].x, t[j].x), mix(t[i].z, t[j].z)};
            if (shades) shades[n] = mix(s[i], s[j]);
            ++n;
        };
        for (std::int32_t i = 0; i < count; ++i) {
            const std::int32_t j = i + 1 == count ? 0 : i + 1;
            const double a = cut->inside(v[i]), b = cut->inside(v[j]);
            if (a >= 0) put(i, i, 0);
            if ((a > 0 && b < 0) || (a < 0 && b > 0)) put(i, j, a / (a - b));
        }
        return n;
    }

    static std::int32_t hookClipFlat(sdk::Vec3Fx* verts, std::int32_t count) {
        count = cutAtWall(verts, nullptr, nullptr, count);
        const auto& g = g_bridge->g_;
        const fixed16_16 nearZ = (*g.renderMode != 1 && *g.flatNearFlag == 0) ? 0x4000 : kOne;
        return clip::clipPolygon3D(verts, nullptr, nullptr, count, nearZ,
            clipScaleX(g), *g.clipYTop / 65536.0, *g.clipYBot / 65536.0);
    }

    static std::int32_t hookClipTextured(sdk::Vec3Fx* verts, sdk::Vec2Fx* uvs, std::int32_t count) {
        count = cutAtWall(verts, uvs, nullptr, count);
        const auto& g = g_bridge->g_;
        if (g_bridge->drawingFar_ && g_bridge->missesWindow(verts, count)) return 0;
        return clip::clipPolygon3D(verts, uvs, nullptr, count, kOne,
            clipScaleX(g), *g.clipYTop / 65536.0, *g.clipYBot / 65536.0);
    }

    static std::int32_t hookClipGouraud(sdk::Vec3Fx* verts, fixed16_16* intensities, std::int32_t count) {
        count = cutAtWall(verts, nullptr, intensities, count);
        const auto& g = g_bridge->g_;
        return clip::clipPolygon3D(verts, nullptr, intensities, count, kOne,
            clipScaleX(g), *g.clipYTop / 65536.0, *g.clipYBot / 65536.0);
    }

    static std::int32_t hookClipTexGouraud(sdk::Vec3Fx* verts, sdk::Vec2Fx* uvs, fixed16_16* intensities,
                                           std::int32_t count) {
        count = cutAtWall(verts, uvs, intensities, count);
        const auto& g = g_bridge->g_;
        return clip::clipPolygon3D(verts, uvs, intensities, count, kOne,
            clipScaleX(g), *g.clipYTop / 65536.0, *g.clipYBot / 65536.0);
    }

    GameTick onTick_{};
    void* context_{};
    Functions f_;
    Globals g_;
    void **openingsStart_{}, **openingsEnd_{};    // see hookAddOpening
    std::uintptr_t base_{}, playerTaskStart_{}, movementStart_{}, damageFuncAddress_{};
    bool exactBuild_{};
    std::vector<void*> installed_;
    std::vector<HookStatus> status_;

    std::atomic<bool> tickBusy_{}, loading_{}, openMainMenuPending_{}, coopPauseMenuOpen_{}, closeMenusPending_{};
    std::atomic<int> skippedAudioPauses_{0};
    std::atomic<bool> networkFreeze_{};
    bool frozeGame_{}; // main thread: g_paused was set by setNetworkFreeze
    std::atomic<bool> endingPending_{false}, endingRunning_{false};
    std::atomic<bool> cutsceneVoting_{false}, skipRequested_{false}, skipGranted_{false};
    std::atomic<std::uint16_t> cutsceneId_{0};
    bool endingHooked_{}, sequenceShifted_{};
    std::atomic_bool movedHorizontally_{};
    Language menuLanguage_{Language::english};
    std::optional<std::uint8_t> savedEndMissionHidden_;
    std::atomic<int> pendingAutomapOpen_{-1};
    std::atomic<std::int32_t> pendingAutomapZoom_{0};
    std::atomic<DWORD> gameThread_{}; // set only while gameTick runs
    std::atomic<DWORD> mainThread_{}; // KEX main thread, from its tick
    bool menuButtonReady_{}, menuLaunchReady_{}, titleBgReady_{}, automapReady_{}, livePauseReady_{};
    bool spriteTintReady_{};
    bool clip3dReady_{};
    void *cleanTitleRhi_{}, *cleanTitleRhiOwner_{};
    bool cleanTitleRhiFailed_{};
    mutable std::mutex automapMutex_;
    AutomapSnapshot publishedAutomap_;
    std::mutex callbackMutex_;
    std::function<void()> openMultiplayer_;
    bool skipsArmed_{}, startingKit_{};
    std::string mapId_;
    std::atomic_int testYaw_{-1};
    static constexpr int kNoTestPitch = 1 << 30;
    std::atomic_int testPitch_{kNoTestPitch};
    std::atomic_uint32_t testMovement_{};
    std::atomic_bool testGod_{};
    std::uint32_t previousTestMovement_{};
    GobArchive* startupArchive_{};
    std::uint8_t startupModFlag_{};
    bool avengerActive_{}, avengerLaunchPending_{};
    std::uint8_t savedSkipBriefing_{}, savedCutscenes_{};
    int suppress_{};
    std::optional<net::Rules> rules_;
    bool aiEnabled_{true};
    std::uint64_t levelInstance_{};
    int lastDeferredWarp_{};

    // per level
    bool tablesBuilt_{}, generatorsParked_{};
    std::array<RSector*, 16> clearGates_{}; // pending gate of each group of marked enemies
    // Stock sprites first, then one slot for every custom character met this session.
    std::vector<sdk::Wax*> waxes_ = std::vector<sdk::Wax*>(net::kSprites.size(), nullptr);
    std::vector<CustomSprite> customs_;
    CharacterResolver characterResolver_;
    std::map<std::pair<int, net::Color>, sdk::Wax*> tintedWaxes_;
    std::vector<Enemy> enemies_;
    std::chrono::steady_clock::time_point nextCorpseScan_{};
    std::vector<RSector*> corpseSectors_;
    // Ground bounds of a far mesh around its origin, in world units.
    struct Footprint {
        double minX{}, maxX{}, minZ{}, maxZ{};
    };
    static Footprint footprintOf(const SecObject& obj, double radius) {
        Footprint out{-radius, radius, -radius, radius};
        const auto& m = obj.transform;
        const bool upright = m[0] == kOne && m[8] == kOne && m[2] == 0 && m[6] == 0;
        if (!obj.asset || !upright) return out;
        std::int32_t count{};
        const sdk::Vec3Fx* verts{};
        std::memcpy(&count, static_cast<const std::byte*>(obj.asset) + 0x04, sizeof count);
        std::memcpy(&verts, static_cast<const std::byte*>(obj.asset) + 0x08, sizeof verts);
        if (!verts || count < 1 || count > 4096) return out;
        out = {1e9, -1e9, 1e9, -1e9};
        for (std::int32_t i = 0; i < count; ++i) {
            const double x = verts[i].x / 65536.0, z = verts[i].z / 65536.0;
            out = {std::min(out.minX, x), std::max(out.maxX, x), std::min(out.minZ, z), std::max(out.maxZ, z)};
        }
        return out;
    }
    // Whether the mesh may show in the portal window being drawn.
    bool inWindow(const SecObject& obj, const Footprint& f) const {
        const auto value = [this](std::uintptr_t rva) { return *reinterpret_cast<const std::int32_t*>(base_ + rva); };
        const auto* camera = reinterpret_cast<const fixed16_16*>(base_ + kCameraMatrixRva);
        sdk::Vec3Fx view{};
        std::memcpy(&view, reinterpret_cast<const std::byte*>(&obj) + 0x30, sizeof view);
        double left = 1e9, right = -1e9;
        int behind = 0;
        for (const double dx : {f.minX, f.maxX})
            for (const double dz : {f.minZ, f.maxZ}) {
                const double x = (view.x + camera[0] * dx + camera[6] * dz) / 65536.0;
                const double z = (view.z + camera[2] * dx + camera[8] * dz) / 65536.0;
                if (z < 1.0) { ++behind; continue; }
                const double sx = value(kViewCenterXRva) + x / z * (value(kViewFocalXRva) / 65536.0);
                left = std::min(left, sx);
                right = std::max(right, sx);
            }
        if (behind) return behind < 4;
        const std::int32_t lo = value(kWindowMinXRva), hi = value(kWindowMaxXRva);
        // A window that touches the edge of the view shows what lies past it too.
        return (right >= lo - 1 || lo <= 0) && (left <= hi + 1 || hi >= value(kViewWidthRva) - 1);
    }
    // KEX redraws a mesh in every portal window that shows its sector, one draw call per
    // triangle: the far range crossed a dozen windows. Skips the triangles beside this one.
    bool missesWindow(const sdk::Vec3Fx* verts, std::int32_t count) const {
        const auto value = [this](std::uintptr_t rva) { return *reinterpret_cast<const std::int32_t*>(base_ + rva); };
        const std::int32_t lo = value(kWindowMinXRva), hi = value(kWindowMaxXRva);
        const double center = value(kViewCenterXRva), focal = value(kViewFocalXRva) / 65536.0;
        bool left = lo > 0, right = hi < value(kViewWidthRva) - 1;
        for (std::int32_t i = 0; i < count && (left || right); ++i) {
            if (verts[i].z < kOne) return false;
            const double x = center + double(verts[i].x) / verts[i].z * focal;
            left = left && x < lo - 1;
            right = right && x > hi + 1;
        }
        return left || right;
    }
    std::vector<std::pair<sdk::Vec2Fx*, fixed16_16>> deckBacks_;   // back corners of the retracting walkways
    struct RetractingDeck {
        RSector* sector;
        const RSector* track;               // the empty pit it slides in
        SecObject* mesh;
        const sdk::Vec2Fx* nose;
        fixed16_16 wall, height, offset;    // height is its second altitude while out
        std::array<fixed16_16, 4> colHeights;   // its collision heights while out
    };
    std::vector<RetractingDeck> decks_;
    std::optional<WallCut> wallCut_;    // set while the objects of a retracting walkway are drawn
    bool drawingFar_{};     // the sector whose objects are being drawn holds far meshes
    std::unordered_map<const SecObject*, Footprint> footprints_;
    struct FarMesh {
        SecObject* obj{};
        double radius{};
        bool grouped{};  // a ridge piece (NO_WALLS or OFFSCREEN home): ranged by kRidgeReach
        double lift{};   // height of its origin above its sector floor
        bool hidden{};
        bool beyond{};   // past its range (with hysteresis)
    };
    std::vector<FarMesh> farMeshes_;
    struct OffscreenProp {
        SecObject* obj{};
        double radius{70.0};
        bool hidden{};
    };
    std::vector<OffscreenProp> offscreen_;
    std::unordered_map<SecObject*, std::chrono::steady_clock::time_point> corpseTimes_;
    std::unordered_map<const SecObject*, std::uint32_t> enemyByObject_;
    std::vector<EntityHandle> targets_; // by enemy id; 0 = the local player
    std::map<EntityHandle, Remote> remotes_;
    EntityHandle nextHandle_{};
    std::unordered_map<const sdk::InfElevator*, std::int32_t> elevatorIds_;
    std::unordered_map<std::int32_t, std::uint32_t> elevatorDrift_;
    std::vector<Generator> generators_;
    std::unordered_set<const SecObject*> levelWeapons_;
    std::unordered_map<SecObject*, PendingShot> pending_;
    std::unordered_map<SecObject*, int> owners_; // live projectile objects
    std::array<EffectOwner, 64> effects_{};
    std::size_t nextEffect_{};
    std::vector<std::function<void()>> deferred_;
    std::vector<EngineEvent> events_;
    int pendingWeapon_{-1};
    sdk::Vec3Fx startPos_{};
    std::int32_t startSector_{-1};
    std::optional<RespawnLocation> localCheckpoint_;
    std::array<std::optional<RespawnLocation>, net::kMaxPlayers> remoteCheckpoints_{};

    SecObject* swappedPlayer_{};
    SecObject* swappedTarget_{};
    std::uint8_t swappedId_{}, savedDead_{};
    sdk::Vec3Fx savedEye_{};
};
} // namespace

std::unique_ptr<IEngineBridge> makeEngineBridge(GameTick onTick, void* context) {
    return std::make_unique<EngineBridge>(onTick, context);
}
} // namespace df::game
