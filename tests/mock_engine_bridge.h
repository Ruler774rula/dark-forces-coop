// A recording IEngineBridge used to drive CoopManager without the game.
// It models only what the coordinator observes: the local player snapshot,
// level object lifetime (handles become invalid when a level is replaced),
// enemies with hit points, and every call the manager makes.
#pragma once

#include "game/engine_interface.h"

#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace dftest {

struct MockEngine final : df::game::IEngineBridge {
    df::game::LocalPlayerSnapshot snapshot;
    std::vector<df::game::EngineEvent> captured;

    // Remote object bookkeeping. loadLevel drops every handle, exactly like the
    // engine does when it replaces the level object store.
    std::set<df::game::EntityHandle> live;
    std::map<df::game::EntityHandle, df::game::RemotePlayerVisual> visuals;
    std::map<std::string, df::game::EntityHandle> handlesByName;
    df::game::EntityHandle nextHandle{0x1000};
    unsigned staleHandleCalls{};

    // Call counters and recordings.
    unsigned installs{}, loads{}, spawns{}, updates{}, despawns{};
    bool aiEnabled{true};
    unsigned aiChanges{};
    std::optional<df::net::Rules> rules;
    bool rulesCleared{};
    std::vector<std::string> hud;
    std::vector<df::game::InfEvent> infs;
    std::vector<df::net::ItemKeyGoalEvent> items;
    std::vector<std::pair<bool, bool>> itemFlags; // (weaponStay, localRecipient)
    std::vector<df::net::ElevatorState> elevatorSamples;
    std::vector<std::vector<df::net::ElevatorState>> appliedElevators;
    std::vector<df::game::EnemyState> enemySamples;
    std::vector<std::vector<df::game::EnemyState>> enemySnapshots;
    std::vector<df::game::EnemyTargetAssignment> targetAssignments;
    std::vector<df::net::EnemyDamageEvent> damageRequests;
    std::vector<df::net::EnemyDamageEvent> damageResults;
    std::vector<df::game::ProjectileDesc> projectiles;
    std::vector<df::net::ExplosionEvent> explosions;
    std::vector<df::net::PlayerCombatEvent> combats;
    std::vector<df::game::RespawnLocation> respawns;
    std::map<std::uint32_t, int> enemyHp;
    std::optional<df::game::RespawnLocation> respawnSpot;
    bool loadSucceeds{true};
    // Native main menu integration: the MULTIJUGADOR callback and the abort.
    std::function<void()> openMultiplayer;
    unsigned openMultiplayerInstalls{};
    unsigned menuReturns{};
    std::vector<std::string> mapSelections;

    bool installHooks() override {
        ++installs;
        return true;
    }
    void uninstallHooks() override {}
    std::vector<df::game::HookStatus> hookStatus() const override { return {}; }
    df::game::LocalPlayerSnapshot localPlayer() const override { return snapshot; }
    std::vector<df::game::EngineEvent> drainLocalEvents() override {
        return std::exchange(captured, {});
    }

    // Like the engine: an archive can only be swapped from the main menu.
    bool selectMap(const std::string& id, const std::filesystem::path&) override {
        if (snapshot.loaded) return false;
        snapshot.mapId = id;
        mapSelections.push_back(id);
        return true;
    }

    bool loadLevel(std::uint8_t index, std::uint8_t difficulty) override {
        ++loads;
        if (!loadSucceeds) return false;
        snapshot.loaded = true;
        snapshot.inMainMenu = false;
        snapshot.loading = false;
        snapshot.levelIndex = index;
        snapshot.difficulty = difficulty;
        ++snapshot.levelInstance;
        dropHandles();
        return true;
    }

    // Simulates the engine replacing its level object store behind the
    // coordinator's back (unload/reload on the same level index).
    void replaceWorld() {
        ++snapshot.levelInstance;
        dropHandles();
    }

    df::game::EntityHandle spawnRemote(const df::game::RemotePlayerVisual& visual) override {
        const auto handle = nextHandle++;
        live.insert(handle);
        visuals[handle] = visual;
        handlesByName[visual.identity.name] = handle;
        ++spawns;
        return handle;
    }
    void updateRemote(df::game::EntityHandle handle, const df::game::RemotePlayerVisual& visual) override {
        if (!live.contains(handle)) {
            ++staleHandleCalls;
            return;
        }
        visuals[handle] = visual;
        ++updates;
    }
    void despawnRemote(df::game::EntityHandle handle) override {
        if (!live.contains(handle)) {
            ++staleHandleCalls;
            return;
        }
        live.erase(handle);
        visuals.erase(handle);
        for (auto entry = handlesByName.begin(); entry != handlesByName.end();) {
            if (entry->second == handle) entry = handlesByName.erase(entry);
            else ++entry;
        }
        ++despawns;
    }
    void setCoopRules(const std::optional<df::net::Rules>& value) override {
        rules = value;
        if (!value) rulesCleared = true;
    }
    void setLocalAiEnabled(bool enabled) override {
        aiEnabled = enabled;
        ++aiChanges;
    }
    void applyInf(const df::game::InfEvent& event) override { infs.push_back(event); }
    std::vector<df::net::ElevatorState> sampleElevators() const override { return elevatorSamples; }
    void applyElevators(std::span<const df::net::ElevatorState> elevators) override {
        appliedElevators.emplace_back(elevators.begin(), elevators.end());
    }
    void applyItem(const df::net::ItemKeyGoalEvent& event, bool weaponStay, bool localRecipient) override {
        items.push_back(event);
        itemFlags.emplace_back(weaponStay, localRecipient);
    }
    std::vector<df::game::EnemyState> sampleEnemies() const override { return enemySamples; }
    void applyEnemySnapshot(std::span<const df::game::EnemyState> enemies) override {
        enemySnapshots.emplace_back(enemies.begin(), enemies.end());
    }
    void redirectEnemyTargets(std::span<const df::game::EnemyTargetAssignment> targets) override {
        targetAssignments.assign(targets.begin(), targets.end());
    }
    std::optional<df::net::EnemyDamageEvent> damageEnemy(const df::net::EnemyDamageEvent& request) override {
        damageRequests.push_back(request);
        const auto entry = enemyHp.find(request.enemyNetId);
        if (entry == enemyHp.end()) return std::nullopt;
        entry->second -= static_cast<int>(request.damage);
        const bool killed = entry->second <= 0;
        for (auto& enemy : enemySamples) {
            if (enemy.enemyNetId == request.enemyNetId) {
                enemy.hp = killed ? 0 : static_cast<std::uint16_t>(entry->second);
            }
        }
        auto result = request;
        result.killed = killed;
        return result;
    }
    void applyEnemyDamageResult(const df::net::EnemyDamageEvent& result) override {
        damageResults.push_back(result);
    }
    void spawnProjectile(const df::game::ProjectileDesc& projectile) override {
        projectiles.push_back(projectile);
    }
    void spawnExplosion(const df::net::ExplosionEvent& explosion) override {
        explosions.push_back(explosion);
    }
    void applyPlayerCombat(const df::net::PlayerCombatEvent& event) override { combats.push_back(event); }
    std::optional<df::game::RespawnLocation> chooseRespawn(std::uint8_t) const override {
        return respawnSpot;
    }
    void respawnLocal(const df::game::RespawnLocation& location) override {
        respawns.push_back(location);
        snapshot.player.pos = location.pos;
        snapshot.player.sectorId = location.sectorId;
        snapshot.player.flags |= df::net::Alive;
        snapshot.player.health = 100;
    }
    void showHudMessage(std::string_view message) override { hud.emplace_back(message); }
    void setOpenMultiplayerCallback(std::function<void()> callback) override {
        openMultiplayer = std::move(callback);
        ++openMultiplayerInstalls;
    }
    bool frozen{};
    void setNetworkFreeze(bool value) override { frozen = value; }
    // Models the pause-menu abort: mission unloaded, main menu showing.
    bool returnToMainMenu() override {
        ++menuReturns;
        abortToMainMenu();
        return true;
    }

    // The campaign ending leaves the mission for the menu once its cutscenes are over.
    int endings{};
    bool playEnding() override {
        ++endings;
        abortToMainMenu();
        return true;
    }

    // Same engine-visible outcome, but initiated by the player instead of the DLL.
    void abortToMainMenu() {
        snapshot.loaded = false;
        snapshot.loading = false;
        snapshot.inMainMenu = true;
        snapshot.player = {};
        dropHandles();
    }

    void dropHandles() {
        live.clear();
        visuals.clear();
        handlesByName.clear();
    }

    [[nodiscard]] const df::game::RemotePlayerVisual* visualOf(std::string_view name) const {
        const auto handle = handlesByName.find(std::string(name));
        if (handle == handlesByName.end()) return nullptr;
        const auto visual = visuals.find(handle->second);
        return visual == visuals.end() ? nullptr : &visual->second;
    }

    [[nodiscard]] bool hasHud(std::string_view text) const {
        for (const auto& line : hud) {
            if (line == text) return true;
        }
        return false;
    }
};

} // namespace dftest
