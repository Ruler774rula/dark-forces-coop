// Full gameplay sync through CoopManager against a recording engine bridge.
// Covers remote player lifecycle, world events, enemy replication, damage
// authority, retargeting, items, combat rules and Doom-style respawning.
#include "test_framework.h"

#include "mock_engine_bridge.h"
#include "test_net_harness.h"

#include "game/coop_manager.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace df::net;
using namespace df::game;
using dftest::identity;
using dftest::MockEngine;
using dftest::occupiedSlots;

namespace {

constexpr Fixed one = 65536;

void configure(MockEngine& engine, std::uint8_t level, std::uint8_t difficulty, Fixed x, Angle yaw) {
    engine.snapshot.loaded = true;
    engine.snapshot.loading = false;
    engine.snapshot.levelIndex = level;
    engine.snapshot.difficulty = difficulty;
    engine.snapshot.levelInstance = 1;
    engine.snapshot.player.pos = {x, 0, 0};
    engine.snapshot.player.yaw = yaw;
    engine.snapshot.player.flags = static_cast<std::uint8_t>(Alive);
    engine.snapshot.player.health = 100;
}

// One host and up to seven clients, each with its own engine and coordinator,
// all driven on the deterministic in-process bus with a virtual clock.
struct Rig {
    dftest::Sim sim;
    std::unique_ptr<dftest::Node> host;
    std::vector<std::unique_ptr<dftest::Node>> clients;
    MockEngine hostEngine;
    std::vector<std::unique_ptr<MockEngine>> clientEngines;
    std::unique_ptr<CoopManager> hostManager;
    std::vector<std::unique_ptr<CoopManager>> clientManagers;
    std::uint8_t level{};
    std::uint8_t difficulty{1};

    void start(Identity hostIdentity, Rules rules = {}, std::uint8_t startLevel = 0,
               std::uint8_t startDifficulty = 1) {
        level = startLevel;
        difficulty = startDifficulty;
        host = dftest::makeNode(sim.bus);
        configure(hostEngine, level, difficulty, 0, 0);
        host->session->host(kGamePort, std::move(hostIdentity), rules, level, difficulty);
        hostManager = std::make_unique<CoopManager>(*host->session, hostEngine);
    }

    // Marks every guest ready and lets the host flip the lobby into the match.
    void startMatch() {
        for (auto& client : clients) client->session->setLobbyReady(true);
        drive(400);
        host->session->startMatch(false); // must be accepted: everyone is ready
        drive(900);
    }

    // A client that joined while the session was already in a match has to ask
    // for entry (drop-in) before its coordinator touches the level.
    void joinLate(std::size_t index) {
        drive(400);
        clients.at(index)->session->joinMatch();
        drive(900);
    }

    MockEngine& addClient(Identity clientIdentity, Fixed x, Angle yaw = 0) {
        clients.push_back(dftest::makeNode(sim.bus));
        auto engine = std::make_unique<MockEngine>();
        configure(*engine, level, difficulty, x, yaw);
        auto* raw = engine.get();
        clientEngines.push_back(std::move(engine));
        clients.back()->session->join({0x7f000001u, kGamePort}, std::move(clientIdentity));
        clientManagers.push_back(std::make_unique<CoopManager>(*clients.back()->session, *raw));
        return *raw;
    }

    void drive(unsigned durationMs, unsigned stepMs = 5) {
        for (unsigned elapsed = 0; elapsed <= durationMs; elapsed += stepMs) {
            host->session->tick(sim.now);
            sim.bus.flushHeld();
            for (auto& client : clients) {
                client->session->tick(sim.now);
                sim.bus.flushHeld();
            }
            hostManager->tick(sim.now);
            for (auto& manager : clientManagers) manager->tick(sim.now);
            sim.now += stepMs;
        }
    }

    [[nodiscard]] std::uint8_t clientId(std::size_t index) const {
        return clients[index]->session->view().localId;
    }
};

const EnemyTargetAssignment* assignmentFor(const std::vector<EnemyTargetAssignment>& assignments,
                                           std::uint32_t enemyNetId) {
    for (const auto& assignment : assignments) {
        if (assignment.enemyNetId == enemyNetId) return &assignment;
    }
    return nullptr;
}

} // namespace

TEST("host and clients reach readiness and sync remote players") {
    Rig rig;
    rig.start(identity("Host"));
    auto& c1 = rig.addClient(identity("C1"), 10 * one, 100);
    auto& c2 = rig.addClient(identity("C2"), 20 * one, 200);
    rig.drive(1300);
    // Nothing may be loaded while the session is still in the lobby.
    CHECK_FALSE(rig.host->session->view().lobby.inMatch);
    CHECK_EQ(rig.hostEngine.loads, 0u);
    for (const auto& engine : rig.clientEngines) CHECK_EQ(engine->loads, 0u);
    rig.startMatch();
    REQUIRE(rig.host->session->view().lobby.inMatch);

    CHECK_EQ(occupiedSlots(rig.host->session->view().lobby), std::uint8_t{3});
    CHECK(rig.host->session->view().lobby.slots[rig.clientId(0)].ready);
    CHECK(rig.host->session->view().lobby.slots[rig.clientId(1)].ready);
    CHECK(rig.hostManager->local().loaded);
    CHECK_EQ(rig.hostManager->local().levelIndex, 0);

    CHECK(rig.hostEngine.aiEnabled);
    CHECK_EQ(rig.hostEngine.loads, 1u); // the start-match transition reloads
    CHECK_EQ(rig.hostEngine.spawns, 2u);
    CHECK_GT(rig.hostEngine.updates, 0u);
    CHECK_EQ(rig.hostEngine.live.size(), std::size_t{2});
    CHECK_EQ(rig.hostEngine.staleHandleCalls, 0u);
    REQUIRE(rig.hostEngine.rules.has_value());
    CHECK(*rig.hostEngine.rules == Rules{});

    for (const auto& engine : rig.clientEngines) {
        CHECK_FALSE(engine->aiEnabled);
        CHECK_EQ(engine->loads, 1u);
        CHECK_EQ(engine->spawns, 2u);
        CHECK_GT(engine->updates, 0u);
        CHECK_EQ(engine->live.size(), std::size_t{2});
        CHECK_EQ(engine->staleHandleCalls, 0u);
    }

    const auto* hostC1 = rig.hostEngine.visualOf("C1");
    REQUIRE(hostC1 != nullptr);
    CHECK_EQ(hostC1->player.pos.x, 10 * one);
    CHECK_EQ(hostC1->player.yaw, 100);
    CHECK_EQ(hostC1->player.playerId, rig.clientId(0));
    const auto* hostC2 = rig.hostEngine.visualOf("C2");
    REQUIRE(hostC2 != nullptr);
    CHECK_EQ(hostC2->player.pos.x, 20 * one);
    CHECK_EQ(hostC2->player.yaw, 200);

    const auto* clientHost = rig.clientEngines[0]->visualOf("Host");
    REQUIRE(clientHost != nullptr);
    CHECK_EQ(clientHost->player.pos.x, 0);
    CHECK(rig.clientEngines[0]->visualOf("C2") != nullptr);
    CHECK(rig.clientEngines[1]->visualOf("C1") != nullptr);

    CHECK(rig.hostEngine.hasHud("C1 joined"));
    CHECK(rig.hostEngine.hasHud("C2 joined"));
    CHECK(rig.clientEngines[0]->hasHud("Host joined"));
    CHECK(rig.clientEngines[0]->hasHud("C2 joined"));

    // Movement and yaw changes stream continuously to every peer.
    c1.snapshot.player.pos.x = 15 * one;
    c1.snapshot.player.yaw = 1234;
    c2.snapshot.player.pos.z = 5 * one;
    rig.drive(400);
    REQUIRE(rig.hostEngine.visualOf("C1") != nullptr);
    CHECK_EQ(rig.hostEngine.visualOf("C1")->player.pos.x, 15 * one);
    CHECK_EQ(rig.hostEngine.visualOf("C1")->player.yaw, 1234);
    REQUIRE(rig.clientEngines[0]->visualOf("C2") != nullptr);
    CHECK_EQ(rig.clientEngines[0]->visualOf("C2")->player.pos.z, 5 * one);
}

TEST("eight players each see the other seven") {
    Rig rig;
    rig.start(identity("Host"));
    for (int i = 0; i < 7; ++i) {
        rig.addClient(identity("C" + std::to_string(i + 1)), static_cast<Fixed>((i + 1) * 10 * one),
                      static_cast<Angle>(i * 100));
    }
    rig.drive(2500);
    rig.startMatch();

    CHECK_EQ(occupiedSlots(rig.host->session->view().lobby), std::uint8_t{8});
    CHECK_EQ(rig.hostEngine.spawns, 7u);
    CHECK_EQ(rig.hostEngine.live.size(), std::size_t{7});
    for (int i = 0; i < 7; ++i) {
        const auto name = "C" + std::to_string(i + 1);
        const auto* visual = rig.hostEngine.visualOf(name);
        REQUIRE(visual != nullptr);
        CHECK_EQ(visual->player.pos.x, static_cast<Fixed>((i + 1) * 10 * one));
        CHECK_EQ(visual->player.yaw, static_cast<Angle>(i * 100));

        auto& engine = *rig.clientEngines[static_cast<std::size_t>(i)];
        CHECK_EQ(engine.spawns, 7u);
        CHECK_EQ(engine.live.size(), std::size_t{7});
        CHECK_EQ(engine.staleHandleCalls, 0u);
        CHECK(engine.visualOf("Host") != nullptr);
        for (int j = 0; j < 7; ++j) {
            if (j == i) continue;
            CHECK_MSG(engine.visualOf("C" + std::to_string(j + 1)) != nullptr,
                      std::string("client ") + std::to_string(i + 1) + " is missing peer " +
                          std::to_string(j + 1));
        }
        CHECK(engine.hasHud("Host joined"));
    }
    CHECK(rig.clientEngines[0]->hasHud("C7 joined"));
    CHECK_EQ(rig.host->session->view().traffic.dropped, 0u);
}

TEST("leaving players are despawned and their handles never go stale") {
    Rig rig;
    rig.start(identity("Host"));
    rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(1300);
    rig.startMatch();
    REQUIRE_EQ(rig.hostEngine.live.size(), std::size_t{2});

    const auto victimId = rig.clientId(1);
    REQUIRE(rig.host->session->kick(victimId, "kicked for testing"));
    rig.drive(800);

    CHECK_EQ(rig.hostEngine.live.size(), std::size_t{1});
    CHECK_EQ(rig.hostEngine.despawns, 1u);
    CHECK_EQ(rig.hostEngine.staleHandleCalls, 0u);
    CHECK(rig.hostEngine.visualOf("C2") == nullptr);
    CHECK(rig.hostEngine.visualOf("C1") != nullptr);
    CHECK(rig.hostEngine.hasHud("C2 left"));

    CHECK_EQ(rig.clientEngines[0]->live.size(), std::size_t{1});
    CHECK_EQ(rig.clientEngines[0]->despawns, 1u);
    CHECK_EQ(rig.clientEngines[0]->staleHandleCalls, 0u);

    CHECK_EQ(rig.clientEngines[1]->live.size(), std::size_t{0});
    CHECK_EQ(rig.clientEngines[1]->despawns, 2u);
    CHECK_EQ(rig.clientEngines[1]->staleHandleCalls, 0u);
    CHECK(rig.clientEngines[1]->aiEnabled);   // restored on shutdown
    CHECK(rig.clientEngines[1]->rulesCleared);
    CHECK_EQ(occupiedSlots(rig.host->session->view().lobby), std::uint8_t{2});
}

TEST("level changes reload every engine and rebuild remote handles") {
    Rig rig;
    rig.start(identity("Host"));
    rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(1300);
    rig.startMatch();
    REQUIRE_EQ(rig.hostEngine.live.size(), std::size_t{2});

    REQUIRE(rig.host->session->changeLevel(3, 2));
    rig.drive(1800);

    CHECK_EQ(rig.host->session->view().level.sessionGeneration, 3u);
    CHECK_EQ(rig.hostEngine.loads, 2u); // start-match plus the level change
    CHECK_EQ(rig.hostEngine.spawns, 4u);   // two before, two after the reload
    CHECK_EQ(rig.hostEngine.despawns, 2u);
    CHECK_EQ(rig.hostEngine.live.size(), std::size_t{2});
    CHECK_EQ(rig.hostEngine.staleHandleCalls, 0u);
    CHECK_EQ(rig.hostEngine.snapshot.levelIndex, 3);
    CHECK_EQ(rig.hostEngine.snapshot.difficulty, 2);
    for (const auto& engine : rig.clientEngines) {
        CHECK_EQ(engine->loads, 2u); // join reload plus the level change
        CHECK_EQ(engine->spawns, 4u);
        CHECK_EQ(engine->despawns, 2u);
        CHECK_EQ(engine->live.size(), std::size_t{2});
        CHECK_EQ(engine->staleHandleCalls, 0u);
        CHECK_EQ(engine->snapshot.levelIndex, 3);
        CHECK_EQ(engine->snapshot.difficulty, 2);
    }
    CHECK(rig.hostEngine.visualOf("C1") != nullptr);
    CHECK(rig.clientEngines[0]->visualOf("Host") != nullptr);

    // The engine replacing its level object store behind our back must not be
    // followed by stale despawn/update calls, and remotes must respawn.
    auto& client = *rig.clientEngines[0];
    const auto spawnsBefore = client.spawns;
    client.replaceWorld();
    rig.drive(600);
    CHECK_EQ(client.spawns, spawnsBefore + 2);
    CHECK_EQ(client.despawns, 2u); // unchanged: handles were already invalid
    CHECK_EQ(client.staleHandleCalls, 0u);
    CHECK_EQ(client.live.size(), std::size_t{2});
    CHECK_EQ(client.loads, 2u);
    CHECK(client.visualOf("Host") != nullptr);
    CHECK(client.visualOf("C2") != nullptr);
}

TEST("client INF events are applied once on the host and every peer") {
    Rig rig;
    rig.start(identity("Host"));
    rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.addClient(identity("C3"), 30 * one);
    rig.drive(1500);
    rig.startMatch();

    rig.clientEngines[0]->captured.push_back(InfEvent{0, 7, 5, 2, 3, 7, 9});
    rig.drive(700);

    REQUIRE_EQ(rig.hostEngine.infs.size(), 1u);
    CHECK_EQ(rig.hostEngine.infs[0].senderId, rig.clientId(0)); // host rewrites the sender
    CHECK_EQ(rig.hostEngine.infs[0].sectorId, 5);
    CHECK_EQ(rig.hostEngine.infs[0].msgType, 7);
    CHECK_EQ(rig.hostEngine.infs[0].param, 9);
    CHECK_EQ(rig.clientEngines[0]->infs.size(), 0u); // the origin already ran it locally
    for (std::size_t i = 1; i < 3; ++i) {
        REQUIRE_EQ(rig.clientEngines[i]->infs.size(), 1u);
        CHECK_EQ(rig.clientEngines[i]->infs[0].senderId, rig.clientId(0));
    }

    // No echo loops: the event count stays flat afterwards.
    rig.drive(2000);
    CHECK_EQ(rig.hostEngine.infs.size(), 1u);
    CHECK_EQ(rig.clientEngines[1]->infs.size(), 1u);
    CHECK_EQ(rig.clientEngines[2]->infs.size(), 1u);
}

TEST("elevator heights flow from the host to every client") {
    Rig rig;
    rig.start(identity("Host"));
    rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(1300);
    rig.startMatch();

    rig.hostEngine.elevatorSamples = {{1, 0x10000, 3}, {2, -0x20000, 1}};
    rig.drive(400);

    CHECK(rig.hostEngine.appliedElevators.empty()); // the host is authoritative
    for (const auto& engine : rig.clientEngines) {
        REQUIRE(!engine->appliedElevators.empty());
        const auto& latest = engine->appliedElevators.back();
        REQUIRE_EQ(latest.size(), std::size_t{2});
        CHECK_EQ(latest[0].id, 1);
        CHECK_EQ(latest[0].height, 0x10000);
        CHECK_EQ(latest[0].state, 3);
        CHECK_EQ(latest[1].height, -0x20000);
    }
}

TEST("shared keys and goals reach peers and late joiners exactly once") {
    Rig rig;
    rig.start(identity("Host")); // sharedKeys and weaponStay default true
    rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(1300);
    rig.startMatch();

    rig.clientEngines[0]->captured.push_back(ItemKeyGoalEvent{0, ItemKind::Key, 0x18, 3, 9});
    rig.clientEngines[0]->captured.push_back(ItemKeyGoalEvent{0, ItemKind::Goal, 4, 0, 0});
    rig.drive(700);

    REQUIRE_EQ(rig.hostEngine.items.size(), 2u);
    CHECK(rig.hostEngine.items[0].kind == ItemKind::Key);
    CHECK_EQ(rig.hostEngine.items[0].id, 0x18);
    CHECK_EQ(rig.hostEngine.items[0].senderId, rig.clientId(0));
    CHECK(rig.hostEngine.itemFlags[0].first);   // weaponStay propagated
    CHECK(rig.hostEngine.itemFlags[0].second);  // shared key: local recipient
    CHECK(rig.hostEngine.items[1].kind == ItemKind::Goal);
    CHECK_FALSE(rig.hostEngine.itemFlags[1].second); // goals are not local recipients

    CHECK_EQ(rig.clientEngines[0]->items.size(), 0u); // origin already applied it
    REQUIRE_EQ(rig.clientEngines[1]->items.size(), 2u);
    CHECK(rig.clientEngines[1]->itemFlags[0].second);

    // A duplicate key is not relayed twice.
    rig.clientEngines[0]->captured.push_back(ItemKeyGoalEvent{0, ItemKind::Key, 0x18, 3, 9});
    rig.drive(500);
    CHECK_EQ(rig.clientEngines[1]->items.size(), 2u);

    // A late joiner receives the persistent progression from the host.
    auto& late = rig.addClient(identity("Late"), 30 * one);
    rig.joinLate(rig.clients.size() - 1);
    const auto key = std::find_if(late.items.begin(), late.items.end(), [](const ItemKeyGoalEvent& item) {
        return item.kind == ItemKind::Key && item.id == 0x18;
    });
    REQUIRE(key != late.items.end());
    const auto index = static_cast<std::size_t>(std::distance(late.items.begin(), key));
    REQUIRE_LT(index, late.itemFlags.size());
    CHECK(late.itemFlags[index].second);
    CHECK(late.itemFlags[index].first);
    CHECK_EQ(key->senderId, rig.clientId(0));
}

TEST("weaponStay and item ownership flags reach every client") {
    Rig rig;
    rig.start(identity("Host"), Rules{8, false, true, false, true, 3}); // weaponStay off
    rig.addClient(identity("C1"), 10 * one);
    rig.drive(1300);
    rig.startMatch();

    rig.clientEngines[0]->captured.push_back(ItemKeyGoalEvent{0, ItemKind::Weapon, 7, 0, 0});
    rig.drive(600);

    REQUIRE_EQ(rig.hostEngine.items.size(), 1u);
    CHECK_FALSE(rig.hostEngine.itemFlags[0].first);  // weaponStay=false
    CHECK_FALSE(rig.hostEngine.itemFlags[0].second); // weapons are not shared
    REQUIRE_EQ(rig.clientEngines[0]->items.size(), 0u);
}

TEST("host enemy snapshots drive client visuals and keep client AI disabled") {
    Rig rig;
    rig.start(identity("Host"));
    rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(1300);
    rig.startMatch();

    std::vector<EnemyState> enemies;
    for (int i = 0; i < 50; ++i) {
        enemies.push_back({static_cast<std::uint32_t>(100 + i),
                           {static_cast<Fixed>(i * one), 0, static_cast<Fixed>(-i * one)},
                           static_cast<Angle>(i % 16384), -1, 0, 0, 10, 0});
    }
    rig.hostEngine.enemySamples = enemies;
    rig.drive(700);

    CHECK(rig.hostEngine.enemySnapshots.empty()); // the host is authoritative
    CHECK(rig.hostEngine.aiEnabled);
    for (const auto& engine : rig.clientEngines) {
        CHECK_FALSE(engine->aiEnabled);
        REQUIRE(!engine->enemySnapshots.empty());
        const auto& latest = engine->enemySnapshots.back();
        REQUIRE_EQ(latest.size(), std::size_t{50}); // both 48-enemy chunks applied
        std::set<std::uint32_t> ids;
        for (const auto& enemy : latest) ids.insert(enemy.enemyNetId);
        CHECK_EQ(ids.size(), std::size_t{50});
        const auto first = std::find_if(latest.begin(), latest.end(),
            [](const EnemyState& enemy) { return enemy.enemyNetId == 149; });
        REQUIRE(first != latest.end());
        CHECK_EQ(first->hp, 10);
    }
}

TEST("the host retargets enemies at the nearest alive player") {
    Rig rig;
    rig.start(identity("Host"));
    rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(1300);
    rig.startMatch();

    rig.hostEngine.enemySamples = {
        {501, {12 * one, 0, 0}, 0, -1, 0, 0, 10, 0},
        {502, {1 * one, 0, 0}, 0, -1, 0, 0, 10, 0},
        {503, {15 * one, 0, 0}, 0, -1, 0, 0, 0, 0}, // dead enemies are skipped
    };
    rig.drive(400);

    REQUIRE_EQ(rig.hostEngine.targetAssignments.size(), std::size_t{2});
    const auto* nearC1 = assignmentFor(rig.hostEngine.targetAssignments, 501);
    REQUIRE(nearC1 != nullptr);
    CHECK_EQ(nearC1->target.playerId, rig.clientId(0));
    const auto handle = rig.hostEngine.handlesByName.find("C1");
    REQUIRE(handle != rig.hostEngine.handlesByName.end());
    CHECK_EQ(nearC1->target.handle, handle->second);
    CHECK_EQ(nearC1->target.pos.x, 10 * one);

    const auto* nearHost = assignmentFor(rig.hostEngine.targetAssignments, 502);
    REQUIRE(nearHost != nullptr);
    CHECK_EQ(nearHost->target.playerId, 0);
    CHECK_EQ(nearHost->target.handle, 0u); // zero is the local Jedi player
    CHECK_NULL(assignmentFor(rig.hostEngine.targetAssignments, 503));
}

TEST("client enemy damage is applied by the host and broadcast") {
    Rig rig;
    rig.start(identity("Host"));
    rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(1300);
    rig.startMatch();

    rig.hostEngine.enemyHp[42] = 20;
    rig.hostEngine.enemySamples = {{42, {5 * one, 0, 0}, 0, -1, 0, 0, 20, 0}};
    rig.clientEngines[0]->captured.push_back(EnemyDamageEvent{0, 5, 42, 10, {5 * one, 0, 0}, false});
    rig.drive(600);

    REQUIRE_EQ(rig.hostEngine.damageRequests.size(), 1u);
    CHECK_EQ(rig.hostEngine.damageRequests[0].attackerId, rig.clientId(0));
    CHECK_EQ(rig.hostEngine.damageRequests[0].damage, 10);
    CHECK(rig.hostEngine.damageResults.empty());
    for (const auto& engine : rig.clientEngines) {
        REQUIRE_EQ(engine->damageResults.size(), 1u);
        CHECK_FALSE(engine->damageResults[0].killed);
        CHECK_EQ(engine->damageResults[0].damage, 10);
    }

    rig.clientEngines[1]->captured.push_back(EnemyDamageEvent{0, 5, 42, 15, {5 * one, 0, 0}, false});
    rig.drive(600);
    REQUIRE_EQ(rig.hostEngine.damageRequests.size(), 2u);
    CHECK_EQ(rig.hostEngine.damageRequests[1].attackerId, rig.clientId(1));
    for (const auto& engine : rig.clientEngines) {
        REQUIRE_EQ(engine->damageResults.size(), 2u);
        CHECK(engine->damageResults[1].killed);
        CHECK_EQ(engine->damageResults[1].damage, 15);
    }
}

TEST("projectiles and explosions replicate without echoing to their owner") {
    Rig rig;
    rig.start(identity("Host"));
    rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(1300);
    rig.startMatch();

    rig.clientEngines[0]->captured.push_back(
        ProjectileSpawnEvent{0, 2, {one, 0, 0}, {0, 0, one}, 9 * one, 21});
    rig.clientEngines[0]->captured.push_back(ExplosionEvent{0, 3, {2 * one, 0, 0}, 4});
    rig.drive(600);

    REQUIRE_EQ(rig.hostEngine.projectiles.size(), 1u);
    CHECK_EQ(rig.hostEngine.projectiles[0].ownerId, rig.clientId(0));
    CHECK_EQ(rig.hostEngine.projectiles[0].projType, 2);
    CHECK_EQ(rig.hostEngine.projectiles[0].damage, 21);
    REQUIRE_EQ(rig.hostEngine.explosions.size(), 1u);
    CHECK_EQ(rig.hostEngine.explosions[0].ownerId, rig.clientId(0));
    CHECK_EQ(rig.hostEngine.explosions[0].sectorId, 4);

    CHECK(rig.clientEngines[0]->projectiles.empty()); // owner already spawned it
    CHECK(rig.clientEngines[0]->explosions.empty());
    for (std::size_t i = 1; i < 2; ++i) {
        REQUIRE_EQ(rig.clientEngines[i]->projectiles.size(), 1u);
        CHECK_EQ(rig.clientEngines[i]->projectiles[0].ownerId, rig.clientId(0));
        REQUIRE_EQ(rig.clientEngines[i]->explosions.size(), 1u);
        CHECK_EQ(rig.clientEngines[i]->explosions[0].ownerId, rig.clientId(0));
    }
}

TEST("doom respawn revives a dead remote player without ending the mission") {
    Rig rig;
    rig.start(identity("Host"));
    auto& c1 = rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(1300);
    rig.startMatch();
    const auto victimId = rig.clientId(0);

    rig.hostEngine.respawnSpot = RespawnLocation{{5 * one, 0, 0}, 7};
    c1.snapshot.player.flags = 0;
    c1.snapshot.player.health = 0;
    rig.drive(1200);
    CHECK_FALSE(rig.host->session->view().lobby.slots[victimId].alive);
    CHECK(rig.clientEngines[0]->respawns.empty()); // respawnDelaySec is 3

    rig.drive(3000);
    REQUIRE_EQ(rig.clientEngines[0]->respawns.size(), 1u);
    CHECK_EQ(rig.clientEngines[0]->respawns[0].pos.x, 5 * one);
    CHECK_EQ(rig.clientEngines[0]->respawns[0].sectorId, 7);
    CHECK((rig.clientEngines[0]->snapshot.player.flags & Alive) == Alive);
    CHECK(rig.clientEngines[1]->combats.empty()); // only the victim is notified
    CHECK(rig.host->session->view().connected());
    CHECK_EQ(rig.host->session->view().level.sessionGeneration, 2u);

    rig.drive(2000);
    CHECK_EQ(rig.clientEngines[0]->respawns.size(), 1u); // no respawn loop
    CHECK_EQ(rig.hostEngine.staleHandleCalls, 0u);
}

TEST("doom respawn disabled leaves the dead player dead") {
    Rig rig;
    rig.start(identity("Host"), Rules{8, false, false, true, true, 3});
    auto& c1 = rig.addClient(identity("C1"), 10 * one);
    rig.drive(1300);
    rig.startMatch();
    const auto victimId = rig.clientId(0);

    rig.hostEngine.respawnSpot = RespawnLocation{{5 * one, 0, 0}, 7};
    c1.snapshot.player.flags = 0;
    rig.drive(6000);

    CHECK(rig.clientEngines[0]->respawns.empty());
    CHECK(rig.clientEngines[0]->combats.empty());
    CHECK_FALSE(rig.host->session->view().lobby.slots[victimId].alive);
    CHECK(rig.host->session->view().connected());
}

TEST("friendly fire filters teammate damage and relays it when enabled") {
    {
        Rig rig;
        rig.start(identity("Host"), Rules{8, false, true, true, true, 3}); // friendlyFire off
        auto& client = rig.addClient(identity("C1"), 10 * one);
        rig.drive(1300);
        rig.startMatch();
        const auto clientId = rig.clientId(0);
        rig.hostEngine.captured.push_back(
            PlayerCombatEvent{clientId, 0, 10, false, {0, 0, 0}, -1});
        rig.drive(600);
        CHECK(client.combats.empty());

        // Self-damage is never teammate damage and is always relayed.
        rig.hostEngine.captured.push_back(
            PlayerCombatEvent{clientId, clientId, 5, false, {0, 0, 0}, -1});
        rig.drive(600);
        REQUIRE_EQ(client.combats.size(), 1u);
        CHECK_EQ(client.combats[0].victimId, clientId);
        CHECK_EQ(client.combats[0].damage, 5);
    }
    {
        Rig rig;
        rig.start(identity("Host"), Rules{8, true, true, true, true, 3}); // friendlyFire on
        auto& client = rig.addClient(identity("C1"), 10 * one);
        rig.drive(1300);
        rig.startMatch();
        const auto clientId = rig.clientId(0);
        rig.hostEngine.captured.push_back(
            PlayerCombatEvent{clientId, 0, 10, false, {0, 0, 0}, -1});
        rig.drive(600);
        REQUIRE_EQ(client.combats.size(), 1u);
        CHECK_EQ(client.combats[0].attackerId, 0);
        CHECK_EQ(client.combats[0].damage, 10);
    }
}

TEST("shutdown clears rules, restores AI and drops every remote") {
    Rig rig;
    rig.start(identity("Host"));
    rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(1300);
    rig.startMatch();
    REQUIRE_EQ(rig.hostEngine.live.size(), std::size_t{2});

    rig.hostManager->shutdown();
    CHECK_EQ(rig.hostEngine.live.size(), std::size_t{0});
    CHECK_EQ(rig.hostEngine.despawns, 2u);
    CHECK_EQ(rig.hostEngine.staleHandleCalls, 0u);
    CHECK(rig.hostEngine.rulesCleared);
    CHECK(rig.hostEngine.aiEnabled);

    for (auto& manager : rig.clientManagers) manager->shutdown();
    for (const auto& engine : rig.clientEngines) {
        CHECK_EQ(engine->live.size(), std::size_t{0});
        CHECK_EQ(engine->staleHandleCalls, 0u);
        CHECK(engine->rulesCleared);
        CHECK(engine->aiEnabled);
    }
}

TEST("lobby sessions never load a level until the host starts the match") {
    Rig rig;
    rig.start(identity("Host"));
    rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(2200);

    CHECK_FALSE(rig.host->session->view().lobby.inMatch);
    CHECK_FALSE(rig.host->session->view().matchJoined);
    CHECK_EQ(rig.hostEngine.loads, 0u);
    CHECK_EQ(rig.hostEngine.spawns, 0u);
    CHECK(rig.hostEngine.live.empty());
    for (const auto& engine : rig.clientEngines) {
        CHECK_EQ(engine->loads, 0u);
        CHECK_EQ(engine->spawns, 0u);
        CHECK(engine->live.empty());
        CHECK_FALSE(engine->rules.has_value()); // no rules before the match either
    }
    CHECK_EQ(rig.hostEngine.hud.size(), std::size_t{0}); // join lines wait for the match

    rig.startMatch();
    CHECK(rig.host->session->view().lobby.inMatch);
    CHECK(rig.host->session->view().matchJoined);
    CHECK_EQ(rig.hostEngine.loads, 1u);
    CHECK_EQ(rig.hostEngine.spawns, 2u);
    CHECK_EQ(rig.hostEngine.live.size(), std::size_t{2});
    for (const auto& engine : rig.clientEngines) {
        CHECK_EQ(engine->loads, 1u);
        CHECK_EQ(engine->spawns, 2u);
        CHECK_EQ(engine->live.size(), std::size_t{2});
        CHECK(engine->rules.has_value());
    }
}

TEST("a late drop-in loads nothing until it calls joinMatch") {
    Rig rig;
    rig.start(identity("Host"));
    auto& early = rig.addClient(identity("Early"), 10 * one);
    rig.drive(1300);
    rig.startMatch();
    REQUIRE(rig.host->session->view().lobby.inMatch);
    REQUIRE_EQ(rig.hostEngine.spawns, 1u);

    rig.addClient(identity("Late"), 30 * one);
    rig.drive(2000);
    const auto lateIndex = rig.clients.size() - 1;
    auto& lateSession = *rig.clients[lateIndex]->session;
    auto& lateEngine = *rig.clientEngines[lateIndex];
    REQUIRE(lateSession.view().connected());
    CHECK(lateSession.view().lobby.inMatch);   // joins an active match
    CHECK_FALSE(lateSession.view().matchJoined); // but does not enter it yet
    CHECK_EQ(lateEngine.loads, 0u);
    CHECK_EQ(lateEngine.spawns, 0u);
    CHECK(lateEngine.live.empty());
    CHECK_EQ(rig.hostEngine.spawns, 1u); // only Early so far
    CHECK_EQ(rig.hostEngine.live.size(), std::size_t{1});

    rig.joinLate(lateIndex);
    CHECK(lateSession.view().matchJoined);
    CHECK_EQ(lateEngine.loads, 1u);
    CHECK_EQ(lateEngine.spawns, 2u); // the host and Early
    CHECK_EQ(lateEngine.live.size(), std::size_t{2});
    CHECK(lateEngine.visualOf("Host") != nullptr);
    CHECK(lateEngine.visualOf("Early") != nullptr);
    CHECK_EQ(rig.hostEngine.spawns, 2u); // Late became visible after joining
    CHECK_EQ(rig.hostEngine.live.size(), std::size_t{2});
    CHECK(early.snapshot.loaded);
}

TEST("a guest aborting to the main menu disconnects instead of relaunching") {
    Rig rig;
    rig.start(identity("Host"));
    auto& c1 = rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(1300);
    rig.startMatch();
    REQUIRE_EQ(rig.hostEngine.live.size(), std::size_t{2});
    auto& engine = *rig.clientEngines[0];
    const auto loadsBefore = engine.loads;
    const auto spawnsBefore = engine.spawns;
    REQUIRE(engine.snapshot.loaded);
    REQUIRE_EQ(loadsBefore, 1u);

    // The player quits the mission from the pause menu back to the front end.
    c1.abortToMainMenu();
    rig.drive(1500);

    const auto view = rig.clients[0]->session->view();
    CHECK_FALSE(view.connected());
    CHECK_EQ(view.status, std::string("Returned to main menu"));
    CHECK_EQ(view.localId, kNoPlayer);
    CHECK_EQ(engine.loads, loadsBefore); // no relaunch loop
    CHECK_EQ(engine.spawns, spawnsBefore);
    CHECK(engine.live.empty());
    CHECK(engine.rulesCleared);
    CHECK(engine.aiEnabled);
    CHECK_EQ(engine.menuReturns, 0u); // it disconnected itself, no abort call
    CHECK(rig.clientManagers[0]->local().inMainMenu);
    CHECK_FALSE(rig.clientManagers[0]->local().loaded);

    CHECK_EQ(occupiedSlots(rig.host->session->view().lobby), std::uint8_t{2});
    CHECK_EQ(rig.hostEngine.live.size(), std::size_t{1});
    CHECK_EQ(rig.hostEngine.despawns, 1u);
    CHECK(rig.hostEngine.hasHud("C1 left"));
}

TEST("a guest is sent back to the main menu when the host leaves, but not when it leaves itself") {
    {
        Rig rig;
        rig.start(identity("Host"));
        rig.addClient(identity("C1"), 10 * one);
        rig.addClient(identity("C2"), 20 * one);
        rig.drive(1300);
        rig.startMatch();
        REQUIRE(rig.hostEngine.snapshot.loaded);
        for (auto* engine : {rig.clientEngines[0].get(), rig.clientEngines[1].get()}) REQUIRE(engine->snapshot.loaded);

        rig.host->session->disconnect();
        rig.drive(1500);
        for (std::size_t i = 0; i < 2; ++i) {
            // First a frozen mission with a notice...
            CHECK_FALSE(rig.clients[i]->session->view().connected());
            CHECK(rig.clientEngines[i]->frozen);
            CHECK_EQ(rig.clientEngines[i]->menuReturns, 0u);
            CHECK_GT(rig.clientManagers[i]->hostLostMenuInMs(), 0u);
        }
        rig.drive(2000);
        for (std::size_t i = 0; i < 2; ++i) {
            // ...then the main menu.
            CHECK_FALSE(rig.clientEngines[i]->frozen);
            CHECK_EQ(rig.clientEngines[i]->menuReturns, 1u);
            CHECK(rig.clientManagers[i]->local().inMainMenu);
            CHECK_EQ(rig.clientManagers[i]->hostLostMenuInMs(), 0u);
        }
    }
    {
        Rig rig;
        rig.start(identity("Host"));
        rig.addClient(identity("C1"), 10 * one);
        rig.drive(1300);
        rig.startMatch();
        REQUIRE(rig.clientEngines[0]->snapshot.loaded);
        REQUIRE(rig.host->session->kick(1));
        rig.drive(4500);
        CHECK_EQ(rig.clientEngines[0]->menuReturns, 1u);
    }
}

TEST("the host quitting to the main menu closes the room for everybody") {
    Rig rig;
    rig.start(identity("Host"));
    rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(1300);
    rig.startMatch();
    REQUIRE(rig.hostEngine.snapshot.loaded);

    rig.hostEngine.abortToMainMenu();
    rig.drive(1500);

    CHECK_FALSE(rig.host->session->view().connected());
    CHECK_FALSE(rig.host->session->view().lobby.inMatch);
    CHECK(rig.hostEngine.rulesCleared);
    CHECK_EQ(rig.hostEngine.menuReturns, 0u);
    rig.drive(CoopManager::kHostLostNoticeMs);
    for (std::size_t i = 0; i < 2; ++i) {
        CHECK_FALSE(rig.clients[i]->session->view().connected());
        CHECK_FALSE(rig.clients[i]->session->view().lobby.inMatch);
        CHECK_EQ(rig.clientEngines[i]->menuReturns, 1u);
    }
    REQUIRE(rig.host->session->host(kGamePort, identity("New host")));
    CHECK_EQ(occupiedSlots(rig.host->session->view().lobby), std::uint8_t{1});
}

TEST("a delayed title screen after unloading still leaves the session without restarting the mission") {
    for (bool hostQuits : {false, true}) {
        Rig rig;
        rig.start(identity("Host"));
        auto& guest = rig.addClient(identity("Guest"), 10 * one);
        rig.drive(1300);
        rig.startMatch();
        auto& engine = hostQuits ? rig.hostEngine : guest;
        const auto loads = engine.loads;
        engine.abortToMainMenu();
        engine.snapshot.inMainMenu = false;
        rig.drive(100);
        engine.snapshot.inMainMenu = true;
        rig.drive(500);
        CHECK_EQ(engine.loads, loads);
        CHECK_FALSE(rig.clients[0]->session->view().connected());
        CHECK_EQ(rig.host->session->view().connected(), !hostQuits);
        CHECK_EQ(rig.host->session->view().lobby.inMatch, !hostQuits);
    }
}

TEST("a guest freezes while the host is quiet and carries on when it is heard again") {
    Rig rig;
    rig.start(identity("Host"));
    auto& client = rig.addClient(identity("C1"), 10 * one);
    rig.drive(1300);
    rig.startMatch();
    REQUIRE(client.snapshot.loaded);

    // Four seconds without the host: the guest is stalled, frozen, and still in the session.
    for (unsigned elapsed = 0; elapsed <= 4000; elapsed += 5) {
        rig.clients[0]->session->tick(rig.sim.now);
        rig.clientManagers[0]->tick(rig.sim.now);
        rig.sim.now += 5;
    }
    const auto stalled = rig.clients[0]->session->view();
    CHECK(stalled.connected());
    CHECK(stalled.hostStalled());
    CHECK(client.frozen);
    CHECK_EQ(client.menuReturns, 0u);

    rig.drive(1500);
    CHECK(rig.clients[0]->session->view().connected());
    CHECK_FALSE(rig.clients[0]->session->view().hostStalled());
    CHECK_FALSE(client.frozen);
    CHECK(client.snapshot.loaded);
    CHECK(rig.host->session->view().lobby.inMatch);
}

TEST("returning the session to the lobby aborts every engine to the main menu") {
    Rig rig;
    rig.start(identity("Host"));
    rig.addClient(identity("C1"), 10 * one);
    rig.addClient(identity("C2"), 20 * one);
    rig.drive(1300);
    rig.startMatch();
    REQUIRE(rig.host->session->view().lobby.inMatch);
    REQUIRE_EQ(rig.hostEngine.live.size(), std::size_t{2});

    REQUIRE(rig.host->session->returnToLobby());
    rig.drive(1500);

    CHECK(rig.host->session->view().connected());
    CHECK_FALSE(rig.host->session->view().lobby.inMatch);
    CHECK_FALSE(rig.host->session->view().matchJoined);
    CHECK_EQ(rig.host->session->view().level.sessionGeneration, 3u);
    CHECK_EQ(rig.hostEngine.menuReturns, 1u);
    CHECK_EQ(rig.hostEngine.loads, 1u); // returning does not reload
    CHECK(rig.hostEngine.live.empty());
    CHECK(rig.hostEngine.rulesCleared);
    CHECK(rig.hostEngine.aiEnabled);
    CHECK(rig.hostManager->local().inMainMenu);
    for (std::size_t i = 0; i < rig.clientEngines.size(); ++i) {
        const auto& engine = *rig.clientEngines[i];
        CHECK(rig.clients[i]->session->view().connected());
        CHECK_EQ(engine.menuReturns, 1u);
        CHECK_EQ(engine.loads, 1u);
        CHECK(engine.live.empty());
        CHECK(engine.rulesCleared);
        CHECK(engine.aiEnabled);
        CHECK(rig.clientManagers[i]->local().inMainMenu);
    }
}

TEST("the bridge exposes the main menu state and the multiplayer callback") {
    Rig rig;
    rig.start(identity("Host"));
    rig.drive(200);
    CHECK_FALSE(rig.hostManager->local().inMainMenu);

    rig.hostEngine.snapshot.inMainMenu = true;
    rig.drive(100);
    CHECK(rig.hostManager->local().inMainMenu);

    bool opened = false;
    rig.hostEngine.setOpenMultiplayerCallback([&opened] { opened = true; });
    CHECK_EQ(rig.hostEngine.openMultiplayerInstalls, 1u);
    REQUIRE(static_cast<bool>(rig.hostEngine.openMultiplayer));
    rig.hostEngine.openMultiplayer();
    CHECK(opened);

    CHECK(rig.hostEngine.returnToMainMenu());
    CHECK_EQ(rig.hostEngine.menuReturns, 1u);
    CHECK(rig.hostEngine.snapshot.inMainMenu);
    CHECK_FALSE(rig.hostEngine.snapshot.loaded);
    rig.drive(100);
    CHECK(rig.hostManager->local().inMainMenu);
    CHECK_FALSE(rig.hostManager->local().loaded);
}

TEST("finishing Arc Hammer plays the ending on every peer, unless cutscenes are off") {
    for (const bool cutscenes : {true, false}) {
        Rig rig;
        Rules rules;
        rules.cutscenes = cutscenes;
        rig.start(identity("Host"), rules, 13);
        auto& client = rig.addClient(identity("C1"), 10 * one);
        rig.drive(1300);
        rig.startMatch();
        REQUIRE(rig.hostEngine.snapshot.loaded);
        const auto before = rig.hostEngine.menuReturns;

        rig.hostEngine.snapshot.missionComplete = true;
        rig.drive(600);
        REQUIRE(rig.host->session->view().lobby.missionComplete);
        rig.host->session->setLobbyReady(true);
        rig.clients[0]->session->setLobbyReady(true);
        rig.drive(900);
        CHECK_FALSE(rig.host->session->view().lobby.inMatch);
        for (auto* engine : {&rig.hostEngine, &client}) CHECK_EQ(engine->endings, cutscenes ? 1 : 0);
        CHECK_EQ(rig.hostEngine.menuReturns - before, cutscenes ? 0u : 1u);
    }
}

TEST("a custom map is mounted from the menu on every peer, then the campaign returns") {
    Rig rig;
    rig.start(identity("Host"));
    auto& client = rig.addClient(identity("C1"), 10 * one);
    const auto resolve = [](const MapRef&) { return std::optional<std::filesystem::path>("map.gob"); };
    rig.hostManager->setMapResolver(resolve);
    rig.clientManagers[0]->setMapResolver(resolve);
    for (auto* engine : {&rig.hostEngine, &client}) engine->abortToMainMenu();
    rig.drive(1300);

    MapRef map{"WPLANT", 1234, {}};
    map.hash[0] = 0xab;
    rig.host->session->updateLobbyConfig(Rules{}, 0, 1, map);
    rig.drive(400);
    CHECK(client.mapSelections.empty()); // nothing is touched while in the lobby
    rig.startMatch();

    const auto id = std::string("ab") + std::string(62, '0');
    for (auto* engine : {&rig.hostEngine, &client}) {
        CHECK(engine->snapshot.loaded);
        CHECK_EQ(engine->snapshot.mapId, id);
        CHECK_EQ(engine->loads, 1u);
    }

    rig.host->session->returnToLobby();
    rig.drive(900);
    CHECK(rig.hostEngine.snapshot.mapId.empty());
    CHECK(client.snapshot.mapId.empty());
}

TEST("a peer without the lobby map does not load another level instead") {
    Rig rig;
    rig.start(identity("Host"));
    auto& client = rig.addClient(identity("C1"), 10 * one);
    rig.hostManager->setMapResolver([](const MapRef&) { return std::optional<std::filesystem::path>("map.gob"); });
    for (auto* engine : {&rig.hostEngine, &client}) engine->abortToMainMenu();
    rig.drive(1300);
    rig.host->session->updateLobbyConfig(Rules{}, 0, 1, MapRef{"WPLANT", 1234, {}});
    rig.drive(400);
    rig.startMatch();
    CHECK(rig.hostEngine.snapshot.loaded);
    CHECK_FALSE(client.snapshot.loaded);
    CHECK_EQ(client.loads, 0u);
}

DFTEST_MAIN

TEST("an idle world costs little bandwidth and still reaches every client") {
    Rig rig;
    rig.start(identity("Host"));
    rig.addClient(identity("C1"), 10 * one);
    rig.drive(1300);
    rig.startMatch();

    // The size of a large mission (Talay: 100 enemies, 51 elevators).
    for (int i = 0; i < 100; ++i) {
        rig.hostEngine.enemySamples.push_back({static_cast<std::uint32_t>(i),
            {static_cast<Fixed>(i * one), 0, 0}, 0, -1, 0, 0, 10, 0});
    }
    for (int i = 0; i < 51; ++i) rig.hostEngine.elevatorSamples.push_back({i, 0, 0});
    rig.drive(2000);

    const auto before = rig.host->session->view().traffic.bytesSent;
    rig.drive(4000);
    const auto perSecond = (rig.host->session->view().traffic.bytesSent - before) / 4;
    std::printf("    idle world, host to one client: %llu bytes/s\n", static_cast<unsigned long long>(perSecond));
    CHECK_LT(perSecond, std::uint64_t{20000});
    REQUIRE(!rig.clientEngines[0]->enemySnapshots.empty());
    CHECK_EQ(rig.clientEngines[0]->enemySnapshots.back().size(), std::size_t{100});

    // A change travels at once.
    rig.hostEngine.enemySamples[7].pos.x = 500 * one;
    rig.hostEngine.enemySamples[7].hp = 3;
    rig.drive(400);
    const auto& latest = rig.clientEngines[0]->enemySnapshots.back();
    const auto moved = std::find_if(latest.begin(), latest.end(),
        [](const EnemyState& enemy) { return enemy.enemyNetId == 7; });
    REQUIRE(moved != latest.end());
    CHECK_EQ(moved->hp, 3);
    CHECK_EQ(moved->pos.x, static_cast<Fixed>(500 * one));
}
