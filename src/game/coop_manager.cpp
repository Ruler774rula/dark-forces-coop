#include "game/coop_manager.h"

#include "common/localization.h"
#include "common/logger.h"
#include "common/map_library.h"

#include <algorithm>
#include <type_traits>
#include <utility>

namespace df::game {
namespace {
constexpr std::uint64_t kPlayerInterval = 36, kWorldInterval = 50;
constexpr std::size_t kMaxDeferred = 512;

std::uint64_t nextTick(std::uint64_t now, std::uint64_t scheduled, std::uint64_t interval) {
    return scheduled ? now + interval - (now - scheduled) % interval : now + interval;
}

template<class Bridge>
void returnToMainMenu(Bridge& engine) {
    if constexpr (requires { engine.returnToMainMenu(); }) engine.returnToMainMenu();
}

template<class Bridge>
bool playEnding(Bridge& engine) {
    if constexpr (requires { engine.playEnding(); }) return engine.playEnding();
    else return false;
}

bool alive(const net::PlayerState& state) { return (state.flags & net::Alive) != 0; }

bool worldEvent(const net::Message& message) {
    return std::holds_alternative<InfEvent>(message) ||
           std::holds_alternative<net::ItemKeyGoalEvent>(message) ||
           std::holds_alternative<ProjectileDesc>(message) ||
           std::holds_alternative<net::ExplosionEvent>(message) ||
           std::holds_alternative<net::EnemyDamageEvent>(message) ||
           std::holds_alternative<net::PlayerCombatEvent>(message);
}
} // namespace

CoopManager::CoopManager(net::CoopSession& session, IEngineBridge& engine) : session_(session), engine_(engine) {}

LocalPlayerSnapshot CoopManager::local() const {
    std::scoped_lock lock(localMutex_);
    return publishedLocal_;
}

void CoopManager::forgetRemote(std::size_t id, bool handlesValid) {
    auto& remote = remotes_[id];
    if (remote.handle && handlesValid) engine_.despawnRemote(remote.handle);
    remote.handle = 0;
    remote.incarnation = 0;
    remote.snapshots.clear();
    respawnAt_[id].reset();
    respawnIssued_[id] = false;
}

void CoopManager::clearWorld(bool handlesValid) {
    for (std::size_t id = 0; id < remotes_.size(); ++id) forgetRemote(id, handlesValid);
    enemies_.clear();
    enemyDelta_.clear();
    elevatorDelta_.clear();
    deferred_.clear();
    ready_ = false;
    nextPlayer_ = nextWorld_ = nextLoad_ = 0;
}

void CoopManager::shutdown() {
    const auto current = engine_.localPlayer();
    clearWorld(wasLoaded_ && current.loaded && !current.loading && current.levelInstance == lastLevelInstance_);
    if (appliedRules_) {
        engine_.setCoopRules(std::nullopt);
        engine_.setLocalAiEnabled(true);
    }
    appliedRules_.reset();
    roster_ = {};
    connected_ = false;
    generation_ = 0;
    waitingForLoad_ = campaignTransition_ = reload_ = sawUnload_ = false;
}

void CoopManager::levelChanged(const net::LevelChange& level) {
    const bool sameObjects = lastLevelInstance_ == local_.levelInstance;
    clearWorld(wasLoaded_ && local_.loaded && !local_.loading && sameObjects);
    generation_ = level.sessionGeneration;
    playerSeq_ = enemySeq_ = 0;
    campaignTransition_ = waitingForLoad_ = sawUnload_ = false;
    reload_ = view_.mode == net::SessionMode::client;
}

void CoopManager::reconcilePlayers() {
    for (std::size_t id = 0; id < remotes_.size(); ++id) {
        if (id == view_.localId) continue;
        auto& remote = remotes_[id];
        const auto& slot = view_.lobby.slots[id];
        const auto incarnation = slot.occupied ? slot.incarnation : 0;
        if (auto& [known, name] = roster_[id]; known != incarnation && local_.loaded) {
            if (known) engine_.showHudMessage(formatText(Text::HudPlayerLeft, name.c_str()));
            if (incarnation) engine_.showHudMessage(formatText(Text::HudPlayerJoined, slot.identity.name.c_str()));
            known = incarnation;
            name = slot.identity.name;
        }
        if (remote.incarnation != incarnation) {
            forgetRemote(id, wasLoaded_ && local_.loaded);
            remote.incarnation = incarnation;
        }
    }
}

void CoopManager::tick(std::uint64_t nowMs) {
    now_ = nowMs;
    auto [next, events] = session_.collect();
    local_ = engine_.localPlayer();
    const bool worldReplaced = lastLevelInstance_ != local_.levelInstance && local_.levelInstance != 0;
    {
        std::scoped_lock lock(localMutex_);
        publishedLocal_ = local_;
    }
    if (!next.connected() || next.epoch != view_.epoch) {
        if (connected_) shutdown();
    }
    const bool wasInMatch = view_.lobby.inMatch && view_.epoch == next.epoch;
    const bool hostLost = view_.connected() && view_.mode == net::SessionMode::client && view_.epoch == next.epoch &&
                          view_.matchJoined && !next.connected() && next.hostLost;
    view_ = std::move(next);
    // A lost host leaves the mission frozen with a notice for a moment, then goes to the menu.
    if (hostLost && (local_.loaded || local_.loading)) hostLostMenuAt_ = now_ + kHostLostNoticeMs;
    if (hostLostMenuAt_ && (view_.connected() || now_ >= hostLostMenuAt_)) {
        hostLostMenuAt_ = 0;
        engine_.setNetworkFreeze(false);
        if (!view_.connected() && (local_.loaded || local_.loading)) returnToMainMenu(engine_);
    }
    // While the host is quiet the guest waits, frozen, for it to come back.
    engine_.setNetworkFreeze(hostLostMenuAt_ != 0 || (view_.hostStalled() && view_.matchJoined && local_.loaded));
    hostLostMenuInMs_.store(hostLostMenuAt_ ? static_cast<std::uint32_t>(hostLostMenuAt_ - now_) : 0,
                            std::memory_order_release);
    if (!view_.connected() || !view_.lobby.inMatch || view_.level.sessionGeneration == 0) {
        if (wasInMatch && view_.connected() && connected_) {
            const bool ending = view_.lobby.campaignEnded && view_.lobby.rules.cutscenes && local_.loaded && local_.mapId.empty() &&
                                local_.levelIndex == net::kCampaignLevelCount - 1;
            if (!ending || !playEnding(engine_)) returnToMainMenu(engine_);
        }
        if (connected_ || generation_ != 0) shutdown();
        // Leave single player with the campaign once the custom match is over.
        if (!local_.mapId.empty() && local_.inMainMenu && !local_.loading) engine_.selectMap({}, {});
        (void)engine_.drainLocalEvents();
        wasLoaded_ = local_.loaded;
        lastLevelInstance_ = local_.levelInstance;
        return;
    }
    if (generation_ != view_.level.sessionGeneration) {
        const bool naturalTransition = campaignTransition_;
        levelChanged(view_.level);
        reload_ |= !naturalTransition && view_.level.sessionGeneration != 1;
    }
    if (!view_.matchJoined) {
        for (const auto& event : events) {
            if (event.epoch == view_.epoch && event.generation == generation_ &&
                worldEvent(event.message) && deferred_.size() < kMaxDeferred) deferred_.push_back(event);
        }
        (void)engine_.drainLocalEvents();
        wasLoaded_ = local_.loaded;
        lastLevelInstance_ = local_.levelInstance;
        return;
    }
    if (!connected_) {
        connected_ = true;
        engine_.setLocalAiEnabled(view_.mode == net::SessionMode::hosting);
    }
    auto effectiveRules = view_.lobby.rules;
    effectiveRules.sharedKeys = view_.lobby.shareKeys();
    if (!appliedRules_ || *appliedRules_ != effectiveRules) {
        appliedRules_ = effectiveRules;
        engine_.setCoopRules(appliedRules_);
    }

    if (!updateLevel(view_.mode == net::SessionMode::hosting, worldReplaced)) {
        (void)engine_.drainLocalEvents();
        wasLoaded_ = local_.loaded;
        lastLevelInstance_ = local_.levelInstance;
        return;
    }

    reconcilePlayers();
    if (ready_) publishCaptured();
    else (void)engine_.drainLocalEvents();

    if (ready_) {
        for (const auto& event : std::exchange(deferred_, {})) applyEvent(event);
    }
    for (const auto& event : events) {
        if (event.epoch == view_.epoch && event.generation == generation_) handleEvent(event);
    }
    if (ready_) {
        updateVisuals();
        updateRespawns();
        publishSnapshots();
    }
    wasLoaded_ = local_.loaded;
    lastLevelInstance_ = local_.levelInstance;
}

bool CoopManager::submit(net::Message message) {
    return session_.send(std::move(message), view_.epoch, generation_);
}

bool CoopManager::updateLevel(bool hosting, bool worldReplaced) {
    const auto& desired = view_.level;
    const auto desiredMap = mapId(desired.map);
    const bool sameLevel = local_.loaded && local_.levelIndex == desired.levelIndex &&
                           local_.difficulty == desired.difficulty && local_.mapId == desiredMap;
    // When all mission objectives are complete on the host, open the co-op ready vote
    // (all ready -> advance immediately; >=50% ready -> 30s countdown; nothing left to play -> lobby).
    if (hosting && sameLevel && ready_ && local_.missionComplete && !view_.lobby.missionComplete) {
        session_.reportMissionComplete();
    }
    if (ready_ && (!sameLevel || worldReplaced || local_.loading)) {
        clearWorld(local_.loaded && wasLoaded_ && !worldReplaced && !local_.loading);
        submit(net::ReadyState{false});
        // The level can disappear several ticks before the title screen is visible.
        // Neither peer should try to reload the old mission during that gap.
        campaignTransition_ = true;
    }
    if (campaignTransition_ && (!local_.loaded || local_.loading)) {
        // An explicit team return has already cleared inMatch in tick(). Reaching
        // the title while still in a match is a local quit, including for the host.
        if (!local_.loading && local_.inMainMenu) {
            submit(net::Disconnect{english(hosting ? Text::HostClosedLobby : Text::ReturnedToMainMenu)});
        }
        return false;
    }
    if (campaignTransition_ && hosting) {
        const auto idx = local_.levelIndex;
        if (desired.map.custom()) {
            const auto level = desired.map.has(idx) ? idx : desired.levelIndex;
            submit(net::LevelChange{level, local_.difficulty, generation_, desired.map.name, desired.map});
        } else if (idx < net::kLevelNames.size()) {
            submit(net::LevelChange{idx, local_.difficulty, generation_, net::kLevelNames[idx]});
        }
        return false;
    }
    campaignTransition_ = false;

    // The archive can only be swapped from the main menu.
    if (!ready_ && local_.mapId != desiredMap) {
        waitingForLoad_ = false;
        if (local_.loading || now_ < nextLoad_) return true;
        if (local_.loaded) {
            returnToMainMenu(engine_);
            nextLoad_ = now_ + 3000;
        } else if (local_.inMainMenu) {
            std::optional<std::filesystem::path> path;
            if (desired.map.custom() && mapResolver_) path = mapResolver_(desired.map);
            const bool selected = desired.map.custom() ? path && engine_.selectMap(desiredMap, *path)
                                                       : engine_.selectMap({}, {});
            if (!selected) nextLoad_ = now_ + 3000;
        }
        return true;
    }

    if (waitingForLoad_) {
        sawUnload_ |= !local_.loaded || local_.loading;
        if (sameLevel && !local_.loading && (sawUnload_ || local_.levelInstance != requestedFromInstance_)) {
            reload_ = waitingForLoad_ = false;
        } else if (now_ >= nextLoad_ && (local_.loaded || local_.inMainMenu) && !local_.loading) {
            // Retry from inside a mission or back at the main menu (never during a briefing).
            waitingForLoad_ = false;
        }
    }

    if (!ready_ && !waitingForLoad_ && !local_.loading && (reload_ || !sameLevel) && now_ >= nextLoad_) {
        requestedFromInstance_ = local_.levelInstance;
        sawUnload_ = !sameLevel;
        waitingForLoad_ = engine_.loadLevel(desired.levelIndex, desired.difficulty);
        nextLoad_ = now_ + (waitingForLoad_ ? 10000 : 3000);
    }
    if (!ready_ && !reload_ && !waitingForLoad_ && sameLevel && !local_.loading) {
        ready_ = true;
        submit(net::ReadyState{true});
    }
    return true;
}

void CoopManager::handleEvent(const net::SessionEvent& event) {
    if (const auto* state = std::get_if<net::PlayerState>(&event.message)) {
        auto& remote = remotes_[state->playerId];
        if (remote.incarnation && remote.incarnation == state->incarnation) {
            remote.snapshots.push(*state, event.receivedAt);
        }
    } else if (ready_) {
        applyEvent(event);
    } else if (worldEvent(event.message) && deferred_.size() < kMaxDeferred) {
        deferred_.push_back(event);
    }
}

void CoopManager::applyEvent(const net::SessionEvent& event) {
    const bool hosting = view_.mode == net::SessionMode::hosting;
    std::visit([&](const auto& payload) {
        using T = std::decay_t<decltype(payload)>;
        if constexpr (std::is_same_v<T, InfEvent>) {
            engine_.applyInf(payload);
        } else if constexpr (std::is_same_v<T, net::ElevatorSync>) {
            engine_.applyElevators(payload.elevators);
        } else if constexpr (std::is_same_v<T, net::ItemKeyGoalEvent>) {
            engine_.applyItem(payload, view_.lobby.rules.weaponStay, payload.senderId == view_.localId ||
                              (payload.kind == net::ItemKind::Key && view_.lobby.shareKeys()));
        } else if constexpr (std::is_same_v<T, net::EnemySnapshot>) {
            if (!hosting) updateEnemyTracks(payload, event.receivedAt);
        } else if constexpr (std::is_same_v<T, net::EnemyDamageEvent>) {
            if (hosting) {
                if (auto result = engine_.damageEnemy(payload)) submit(*result);
            } else {
                engine_.applyEnemyDamageResult(payload);
            }
        } else if constexpr (std::is_same_v<T, ProjectileDesc>) {
            engine_.spawnProjectile(payload);
        } else if constexpr (std::is_same_v<T, net::ExplosionEvent>) {
            engine_.spawnExplosion(payload);
        } else if constexpr (std::is_same_v<T, net::PlayerCombatEvent>) {
            if (!hosting) {
                if (payload.victimId == view_.localId && !payload.died && payload.damage == 0 &&
                    payload.respawnSector >= 0) {
                    engine_.respawnLocal({payload.respawn, payload.respawnSector});
                } else if (payload.victimId == view_.localId) {
                    engine_.applyPlayerCombat(payload);
                }
            }
        }
    }, event.message);
}

void CoopManager::publishCaptured() {
    const bool hosting = view_.mode == net::SessionMode::hosting;
    for (auto& event : engine_.drainLocalEvents()) {
        std::visit([&](auto& payload) {
            using T = std::decay_t<decltype(payload)>;
            if constexpr (std::is_same_v<T, net::PlayerCombatEvent>) {
                if (!hosting || payload.victimId >= net::kMaxPlayers) return;
                const bool teammate = payload.attackerId < net::kMaxPlayers && payload.attackerId != payload.victimId;
                if (teammate && !view_.lobby.rules.friendlyFire) return;
                if (payload.died && view_.lobby.rules.doomRespawn) {
                    const auto delay = std::uint64_t(view_.lobby.rules.respawnDelaySec) * 1000;
                    respawnAt_[payload.victimId] = now_ + delay;
                    respawnIssued_[payload.victimId] = false;
                }
            }
            submit(payload);
        }, event);
    }
}

void CoopManager::updateEnemyTracks(const net::EnemySnapshot& batch, std::uint64_t receivedAt) {
    for (const auto& enemy : batch.enemies) {
        if (enemies_.size() >= 2048 && !enemies_.contains(enemy.enemyNetId)) continue;
        auto& track = enemies_[enemy.enemyNetId];
        net::PlayerState motion;
        motion.pos = enemy.pos;
        motion.yaw = enemy.yaw;
        motion.sectorId = enemy.sectorId;
        motion.flags = enemy.hp > 0 ? net::Alive : 0;
        motion.seq = batch.seq;
        motion.timestampMs = batch.timestampMs;
        track.snapshots.push(motion, receivedAt);
        track.state = enemy;
        track.seenAt = receivedAt;
    }
}

void CoopManager::updateVisuals() {
    for (std::uint8_t id = 0; id < net::kMaxPlayers; ++id) {
        auto& remote = remotes_[id];
        if (!remote.incarnation || id == view_.localId) continue;
        const auto sample = remote.snapshots.sample(now_);
        if (!sample || (sample->flags & net::InLevel) == 0) continue;
        const RemotePlayerVisual visual{view_.lobby.slots[id].identity, *sample};
        if (!remote.handle) remote.handle = engine_.spawnRemote(visual);
        if (remote.handle) engine_.updateRemote(remote.handle, visual);
    }

    if (view_.mode != net::SessionMode::client || enemies_.empty()) return;
    std::erase_if(enemies_, [&](const auto& entry) {
        return now_ >= entry.second.seenAt && now_ - entry.second.seenAt > 1500;
    });
    std::vector<EnemyState> visible;
    visible.reserve(enemies_.size());
    for (const auto& [id, track] : enemies_) {
        (void)id;
        auto enemy = track.state;
        if (const auto sample = track.snapshots.sample(now_)) {
            enemy.pos = sample->pos;
            enemy.yaw = sample->yaw;
            enemy.sectorId = sample->sectorId;
        }
        visible.push_back(enemy);
    }
    engine_.applyEnemySnapshot(visible);
}

void CoopManager::publishSnapshots() {
    if (now_ >= nextPlayer_) {
        nextPlayer_ = nextTick(now_, nextPlayer_, kPlayerInterval);
        auto snapshot = local_.player;
        snapshot.playerId = view_.localId;
        snapshot.seq = ++playerSeq_;
        snapshot.timestampMs = static_cast<std::uint32_t>(now_);
        snapshot.flags |= net::InLevel;
        submit(snapshot);
    }
    if (view_.mode != net::SessionMode::hosting || now_ < nextWorld_) return;
    nextWorld_ = nextTick(now_, nextWorld_, kWorldInterval);

    std::vector<EnemyTarget> targets;
    if (alive(local_.player)) targets.push_back({view_.localId, 0, local_.player.pos, local_.player.sectorId});
    for (std::uint8_t id = 1; id < net::kMaxPlayers; ++id) {
        const auto& remote = remotes_[id];
        if (const auto state = remote.snapshots.sample(now_); remote.handle && state && alive(*state)) {
            targets.push_back({id, remote.handle, state->pos, state->sectorId});
        }
    }
    const auto enemies = engine_.sampleEnemies();
    std::vector<EnemyTargetAssignment> assignments;
    if (!targets.empty()) {
        assignments.reserve(enemies.size());
        for (const auto& enemy : enemies) {
            if (enemy.hp == 0) continue;
            const auto distance = [&](const EnemyTarget& target) {
                const double x = double(enemy.pos.x) - target.pos.x;
                const double y = double(enemy.pos.y) - target.pos.y;
                const double z = double(enemy.pos.z) - target.pos.z;
                return x * x + y * y + z * z;
            };
            const auto nearest = std::min_element(targets.begin(), targets.end(), [&](const auto& a, const auto& b) {
                return distance(a) < distance(b);
            });
            assignments.push_back({enemy.enemyNetId, *nearest});
        }
    }
    engine_.redirectEnemyTargets(assignments);

    auto changed = enemies;
    std::erase_if(changed, [&](const auto& enemy) { return !enemyDelta_.due(enemy.enemyNetId, enemy, now_); });
    for (std::size_t i = 0; i < changed.size(); i += net::kMaxEnemies) {
        const auto end = std::min(i + net::kMaxEnemies, changed.size());
        submit(net::EnemySnapshot{++enemySeq_, static_cast<std::uint32_t>(now_),
            {changed.begin() + i, changed.begin() + end}});
    }
    auto elevators = engine_.sampleElevators();
    std::erase_if(elevators, [&](const auto& elevator) {
        return !elevatorDelta_.due(static_cast<std::uint32_t>(elevator.id), elevator, now_);
    });
    for (std::size_t i = 0; i < elevators.size(); i += net::kMaxElevators) {
        const auto end = std::min(i + net::kMaxElevators, elevators.size());
        submit(net::ElevatorSync{{elevators.begin() + i, elevators.begin() + end}});
    }
}

void CoopManager::updateRespawns() {
    if (view_.mode != net::SessionMode::hosting || !view_.lobby.rules.doomRespawn) return;
    for (std::uint8_t id = 0; id < net::kMaxPlayers; ++id) {
        const auto& slot = view_.lobby.slots[id];
        if (!slot.occupied) continue;
        auto& deadline = respawnAt_[id];
        const bool dead = id == view_.localId ? !alive(local_.player) : !slot.alive;
        auto& issued = respawnIssued_[id];
        if (issued && !dead) {
            deadline.reset();
            issued = false;
        }
        if (!deadline && dead) {
            deadline = now_ + 1000 * std::uint64_t(view_.lobby.rules.respawnDelaySec);
        }
        if (!deadline || now_ < *deadline) continue;
        const auto location = engine_.chooseRespawn(id);
        if (!location) {
            deadline = now_ + 1000;
            continue;
        }
        if (id == view_.localId) engine_.respawnLocal(*location);
        submit(net::PlayerCombatEvent{id, net::kNoPlayer, 0, false, location->pos, location->sectorId});
        issued = true;
        deadline = now_ + 1000;
    }
}
} // namespace df::game
