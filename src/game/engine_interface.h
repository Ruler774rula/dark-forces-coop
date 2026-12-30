#pragma once

#include "common/localization.h"
#include "net/protocol.h"

#include <filesystem>
#include <functional>
#include <memory>

namespace df::game {
using EnemyState = net::EnemyState;
using InfEvent = net::WorldInfEvent;
using ProjectileDesc = net::ProjectileSpawnEvent;
using EntityHandle = std::uintptr_t;

struct LocalPlayerSnapshot {
    bool loaded{};
    std::uint8_t levelIndex{}, difficulty{};
    net::PlayerState player;
    bool loading{};
    std::uint64_t levelInstance{}; // Changes when the engine replaces the level object store.
    bool missionComplete{};
    // Front end: title screen, main menu or one of its submenus. False in a level, in the
    // opening intro and in the briefing or cutscene screens between missions.
    bool inMainMenu{};
    bool pauseMenuOpen{}; // native in-game Esc pause menu or prompt dialog is open
    std::string mapId; // custom mission mounted by the bridge, empty for the campaign
};
struct RemotePlayerVisual {
    net::Identity identity;
    net::PlayerState player;
};
struct EnemyTarget {
    std::uint8_t playerId{};
    EntityHandle handle{}; // Zero represents the local Jedi player.
    net::Vec3 pos;
    std::int32_t sectorId{-1};
};
struct EnemyTargetAssignment { std::uint32_t enemyNetId{}; EnemyTarget target; };
struct RespawnLocation { net::Vec3 pos; std::int32_t sectorId{-1}; };
struct HookStatus {
    std::string name;
    bool resolved{};
    Text detail{};
    Text title{Text::None};
    unsigned resolvedCount{}, totalCount{};
};
struct AutomapMarker {
    std::uint8_t playerId{};
    net::Identity identity;
    net::Vec3 pos;
    net::Angle yaw{};
    std::int32_t layer{};
    bool alive{true};
};
struct AutomapSnapshot {
    bool active{};
    bool remaster{true};
    bool allLayers{};
    std::int32_t layer{};
    net::Fixed centerX{};
    net::Fixed centerZ{};
    net::Fixed zoom{};
    std::int32_t screenCx{};
    std::int32_t screenCy{};
    float scaleX{1.0f};
    float scaleY{1.0f};
    std::vector<AutomapMarker> teammates;
};
struct AutomapScreenPoint { float x{}; float y{}; };

// Exact Jedi Engine automap world->screen projection (matches Automap_DrawPlayer 0xA6030).
inline AutomapScreenPoint projectAutomapPoint(const AutomapSnapshot& map, net::Fixed worldX, net::Fixed worldZ,
                                              float viewportW, float viewportH) {
    const auto sxFixed = static_cast<std::int64_t>(static_cast<std::int32_t>(map.scaleX * 65536.0f));
    const auto syFixed = static_cast<std::int64_t>(static_cast<std::int32_t>(map.scaleY * 65536.0f));
    const std::int64_t scaleX = (sxFixed * static_cast<std::int64_t>(map.zoom)) >> 16;
    const std::int64_t scaleY = -((syFixed * static_cast<std::int64_t>(map.zoom)) >> 16);
    float sx = static_cast<float>(map.screenCx) +
               static_cast<float>(static_cast<std::int64_t>(worldX - map.centerX) * scaleX) / 4294967296.0f;
    float sy = static_cast<float>(map.screenCy) +
               static_cast<float>(static_cast<std::int64_t>(worldZ - map.centerZ) * scaleY) / 4294967296.0f;
    if (!map.remaster) {
        sx *= viewportW / 320.0f;
        sy *= viewportH / 200.0f;
    }
    return {sx, sy};
}

using EngineEvent = std::variant<InfEvent, net::ItemKeyGoalEvent, net::EnemyDamageEvent, ProjectileDesc,
                                 net::ExplosionEvent, net::PlayerCombatEvent>;

// All gameplay calls happen on the Jedi main thread. A remote handle belongs to
// the current loaded level. The bridge invalidates outstanding handles at unload.
// Recorded local events must exclude effects caused by applying network events.
// loadLevel returns true once the engine accepts the load request. It warps a running
// mission, or starts one directly from the main menu; anywhere else it returns false.
class IEngineBridge {
public:
    virtual ~IEngineBridge() = default;
    virtual bool installHooks() = 0;
    virtual void uninstallHooks() = 0;
    virtual std::vector<HookStatus> hookStatus() const = 0;
    virtual LocalPlayerSnapshot localPlayer() const = 0;
    virtual std::vector<EngineEvent> drainLocalEvents() = 0;
    virtual bool loadLevel(std::uint8_t index, std::uint8_t difficulty) = 0;
    virtual EntityHandle spawnRemote(const RemotePlayerVisual& visual) = 0;
    virtual void updateRemote(EntityHandle handle, const RemotePlayerVisual& visual) = 0;
    virtual void despawnRemote(EntityHandle handle) = 0;
    virtual void setCoopRules(const std::optional<net::Rules>& rules) = 0;
    virtual void setLocalAiEnabled(bool enabled) = 0;
    virtual void applyInf(const InfEvent& event) = 0;
    virtual std::vector<net::ElevatorState> sampleElevators() const = 0;
    virtual void applyElevators(std::span<const net::ElevatorState> elevators) = 0;
    virtual void applyItem(const net::ItemKeyGoalEvent& event, bool weaponStay, bool localRecipient) = 0;
    virtual std::vector<EnemyState> sampleEnemies() const = 0;
    virtual void applyEnemySnapshot(std::span<const EnemyState> enemies) = 0;
    virtual void redirectEnemyTargets(std::span<const EnemyTargetAssignment> targets) = 0;
    virtual std::optional<net::EnemyDamageEvent> damageEnemy(const net::EnemyDamageEvent& request) = 0;
    virtual void applyEnemyDamageResult(const net::EnemyDamageEvent& result) = 0;
    virtual void spawnProjectile(const ProjectileDesc& projectile) = 0;
    virtual void spawnExplosion(const net::ExplosionEvent& explosion) = 0;
    virtual void applyPlayerCombat(const net::PlayerCombatEvent& event) = 0;
    virtual std::optional<RespawnLocation> chooseRespawn(std::uint8_t playerId) const = 0;
    virtual void respawnLocal(const RespawnLocation& location) = 0;
    virtual void showHudMessage(std::string_view) {} // optional native HUD line
    // Called on the KEX main thread when the native Multiplayer menu entry is activated.
    virtual void setOpenMultiplayerCallback(std::function<void()>) {}
    // Aborts the running mission back to the main menu, like the pause menu does.
    virtual bool returnToMainMenu() { return false; }
    // Holds the running mission still (like the pause key) while the host cannot be heard.
    virtual void setNetworkFreeze(bool) {}
    // Ends the completed last mission of the campaign: the game's ending cutscenes (unless
    // the player turned cutscenes off) and then the main menu.
    virtual bool playEnding() { return false; }
    virtual bool endingPlaying() const { return false; }
    // The cutscene on screen (0 for none) and whether the player has tried to skip it.
    struct Cutscene { std::uint16_t id{}; bool skipRequested{}; };
    virtual Cutscene cutscene() const { return {}; }
    // While voting, the player's skip button only raises skipRequested: skipCutscene() skips.
    virtual void setCutsceneVoting(bool) {}
    virtual void skipCutscene() {}
    virtual void openMainMenu() {}
    // Mounts a custom mission archive (empty id restores the campaign). Only works from
    // the main menu; returns true once localPlayer().mapId matches.
    virtual bool selectMap(const std::string& /*id*/, const std::filesystem::path& /*gob*/) { return false; }
    // Where a custom character's WAX file lives on this machine, if it has it. Called on the game thread.
    using CharacterResolver = std::function<std::optional<std::filesystem::path>(net::CharacterId)>;
    virtual void setCharacterResolver(CharacterResolver) {}
    virtual AutomapSnapshot automapState() const { return {}; }
    virtual void setYawForTest(double) {}
    virtual void setPitchForTest(int) {}
    virtual void setWalkForTest(bool, bool, bool = false) {}
    virtual void setGodForTest(bool) {}
    virtual void setAutomapForTest(bool /*open*/, std::int32_t /*zoom*/ = 0) {}
    virtual void completeMissionForTest() {}
};

using GameTick = void (*)(void* context);
std::unique_ptr<IEngineBridge> makeEngineBridge(GameTick onTick, void* context);
} // namespace df::game
