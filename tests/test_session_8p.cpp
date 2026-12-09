// 8-player LAN session tests: real localhost UDP for the full lobby flow,
// plus a deterministic in-process bus for capacity, kick/rejoin, discovery,
// rule propagation, loss/duplication/reordering and timeout behaviour.
#include "test_framework.h"

#include "test_net_harness.h"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <set>
#include <string>
#include <vector>

using namespace df::net;
using dftest::identity;
using dftest::occupiedSlots;
using dftest::realDrive;
using dftest::realDriveUntil;

namespace {

constexpr std::uint16_t kRealLobbyPort = 28215;
constexpr std::uint16_t kRealDiscoveryPort = 28216;

bool allConnected(const std::vector<std::unique_ptr<CoopSession>>& clients) {
    return std::all_of(clients.begin(), clients.end(),
                       [](const auto& client) { return client->view().connected(); });
}

std::vector<CoopSession*> pointers(std::unique_ptr<CoopSession>& host,
                                   std::vector<std::unique_ptr<CoopSession>>& clients) {
    std::vector<CoopSession*> all{host.get()};
    for (auto& client : clients) all.push_back(client.get());
    return all;
}

std::set<std::uint8_t> localIds(const std::vector<std::unique_ptr<CoopSession>>& clients) {
    std::set<std::uint8_t> ids;
    for (const auto& client : clients) {
        if (client->view().connected()) ids.insert(client->view().localId);
    }
    return ids;
}

std::int32_t fixed(int value) { return static_cast<std::int32_t>(value * 65536); }

} // namespace

TEST("eight players join, sync state, chat and change level over real localhost UDP") {
    auto host = std::make_unique<CoopSession>();
    REQUIRE(host->host(kRealLobbyPort, identity("Host"), {}, 0, 1));
    std::vector<std::unique_ptr<CoopSession>> clients;
    for (int i = 0; i < 7; ++i) {
        auto client = std::make_unique<CoopSession>();
        REQUIRE(client->join({0x7f000001u, kRealLobbyPort}, identity("Client " + std::to_string(i + 1))));
        clients.push_back(std::move(client));
    }
    auto all = pointers(host, clients);
    REQUIRE(realDriveUntil([&] { return allConnected(clients); }, 6000, all));
    realDrive(400, all); // let the final LobbyState broadcast settle

    CHECK_EQ(localIds(clients).size(), std::size_t{7});
    for (const auto& client : clients) {
        CHECK(client->view().connected());
        CHECK_EQ(client->view().mode, SessionMode::client);
        CHECK_GE(client->view().localId, std::uint8_t{1});
        CHECK_LT(client->view().localId, static_cast<std::uint8_t>(kMaxPlayers));
        CHECK_EQ(occupiedSlots(client->view().lobby), std::uint8_t{8});
        CHECK_EQ(client->view().lobby.slots[kHostId].identity.name, std::string("Host"));
        // Protocol v2: joining puts everyone in the lobby, not in the match.
        CHECK_FALSE(client->view().lobby.inMatch);
        CHECK_FALSE(client->view().matchJoined);
        CHECK_EQ(client->view().level.sessionGeneration, 1u);
    }
    CHECK_EQ(host->view().mode, SessionMode::hosting);
    CHECK_EQ(host->view().localId, kHostId);
    CHECK_EQ(occupiedSlots(host->view().lobby), std::uint8_t{8});
    CHECK_EQ(host->view().lobby.slots[kHostId].identity.name, std::string("Host"));
    CHECK_FALSE(host->view().lobby.inMatch);
    CHECK_FALSE(host->view().matchJoined);

    // Gameplay state is gated while in the lobby: this update must be dropped.
    {
        PlayerState early;
        early.seq = 1;
        early.timestampMs = 900;
        early.pos = {fixed(99), 0, 0};
        early.health = 55;
        early.flags = static_cast<std::uint8_t>(Alive | InLevel);
        CHECK(clients[0]->send(early));
        realDrive(300, all);
        const auto id = clients[0]->view().localId;
        CHECK_EQ(host->view().lobby.slots[id].health, static_cast<std::uint16_t>(100));
    }

    // Everyone marks themselves ready, including a toggled slot.
    for (int i = 0; i < 7; ++i) {
        CHECK(clients[static_cast<std::size_t>(i)]->setLobbyReady(true));
    }
    realDrive(500, all);
    CHECK(clients[0]->setLobbyReady(false));
    realDrive(300, all);
    CHECK_FALSE(host->view().lobby.slots[clients[0]->view().localId].lobbyReady);
    CHECK(clients[0]->setLobbyReady(true));
    realDrive(500, all);
    for (int i = 0; i < 7; ++i) {
        const auto id = clients[static_cast<std::size_t>(i)]->view().localId;
        CHECK(host->view().lobby.slots[id].lobbyReady);
    }

    // The host flips the lobby into the match; the generation advances.
    REQUIRE(host->startMatch());
    realDrive(800, all);
    for (auto* session : all) {
        CHECK(session->view().lobby.inMatch);
        CHECK(session->view().matchJoined);
        CHECK_EQ(session->view().level.sessionGeneration, 2u);
    }

    // Every client publishes a PlayerState; the host and all peers converge.
    for (int i = 0; i < 7; ++i) {
        PlayerState state;
        state.seq = 2;
        state.timestampMs = 1000;
        state.pos = {static_cast<Fixed>((i + 1) * 65536), 0, 0};
        state.yaw = static_cast<Angle>(100 + i);
        state.health = static_cast<std::uint16_t>(90 + i);
        state.shields = static_cast<std::uint16_t>(i);
        state.flags = static_cast<std::uint8_t>(Alive | InLevel);
        CHECK(clients[static_cast<std::size_t>(i)]->send(state));
    }
    realDrive(900, all);
    for (int i = 0; i < 7; ++i) {
        const auto id = clients[static_cast<std::size_t>(i)]->view().localId;
        REQUIRE(id < static_cast<std::uint8_t>(kMaxPlayers));
        CHECK_EQ(host->view().lobby.slots[id].health, static_cast<std::uint16_t>(90 + i));
        CHECK(host->view().lobby.slots[id].alive);
        for (int j = 0; j < 7; ++j) {
            CHECK_EQ(clients[static_cast<std::size_t>(j)]->view().lobby.slots[id].health,
                     static_cast<std::uint16_t>(90 + i));
        }
    }

    // Chat is relayed to all eight participants, including the sender.
    for (int i = 0; i < 7; ++i) {
        CHECK(clients[static_cast<std::size_t>(i)]->send(
            ChatMessage{0, "hello from client " + std::to_string(i + 1)}));
    }
    CHECK(host->send(ChatMessage{0, "hello from host"}));
    realDrive(900, all);
    for (auto* session : all) CHECK_EQ(session->view().chat.size(), std::size_t{8});
    for (int i = 0; i < 7; ++i) {
        CHECK_EQ(clients[static_cast<std::size_t>(i)]->view().chat.size(), std::size_t{8});
    }

    // A level change reaches every peer with an incremented generation.
    REQUIRE(host->changeLevel(7, 2));
    realDrive(900, all);
    for (auto* session : all) {
        CHECK_EQ(session->view().level.levelIndex, 7);
        CHECK_EQ(session->view().level.difficulty, 2);
        CHECK_EQ(session->view().level.sessionGeneration, 3u);
        CHECK_EQ(session->view().level.levelName, std::string(kLevelNames[7]));
    }

    // One client leaves: the host frees the slot and the others see it.
    const auto leavingId = clients[3]->view().localId;
    REQUIRE(clients[3]->disconnect("bye now"));
    realDrive(400, all);
    CHECK_FALSE(clients[3]->view().connected());
    CHECK_EQ(clients[3]->view().status, std::string("bye now"));
    CHECK(realDriveUntil([&] { return !host->view().lobby.slots[leavingId].occupied; }, 2000, all));
    CHECK(realDriveUntil(
        [&] {
            return std::all_of(clients.begin(), clients.end(), [&](const auto& client) {
                return !client->view().connected() || !client->view().lobby.slots[leavingId].occupied;
            });
        },
        2500, all));

    // Everyone else disconnects; only the host slot remains occupied.
    for (std::size_t i = 0; i < clients.size(); ++i) {
        if (i != 3) (void)clients[i]->disconnect("done");
    }
    realDrive(1800, all);
    CHECK_EQ(occupiedSlots(host->view().lobby), std::uint8_t{1});
    CHECK(host->view().lobby.slots[kHostId].occupied);
    host->stop();
    CHECK_FALSE(host->view().connected());
}

TEST("a ninth player is rejected by an eight-slot lobby") {
    dftest::Lobby lobby;
    lobby.startHost(identity("Full Host"));
    for (int i = 0; i < 7; ++i) lobby.addClient(identity("Client " + std::to_string(i + 1)));
    lobby.drive(1500);
    for (const auto& client : lobby.clients) CHECK(client->session->view().connected());
    CHECK_EQ(occupiedSlots(lobby.host->session->view().lobby), std::uint8_t{8});

    auto* ninth = lobby.addClient(identity("Ninth"));
    lobby.drive(800);
    const auto view = ninth->session->view();
    CHECK_FALSE(view.connected());
    CHECK_EQ(view.mode, SessionMode::closing);
    CHECK_EQ(view.status, std::string("Lobby is full"));
    CHECK_EQ(occupiedSlots(lobby.host->session->view().lobby), std::uint8_t{8});

    // The full lobby keeps working after the rejection.
    CHECK(lobby.clients[0]->session->send(ChatMessage{0, "still here"}));
    lobby.drive(300);
    CHECK_EQ(lobby.host->session->view().chat.size(), std::size_t{1});
}

TEST("kick frees a slot and the rejoin gets a fresh incarnation") {
    dftest::Lobby lobby;
    lobby.startHost();
    auto* alpha = lobby.addClient(identity("Alpha"));
    auto* beta = lobby.addClient(identity("Beta"));
    lobby.drive(1200);
    REQUIRE(alpha->session->view().connected());
    REQUIRE(beta->session->view().connected());

    const auto victimId = beta->session->view().localId;
    const auto oldIncarnation = lobby.host->session->view().lobby.slots[victimId].incarnation;
    CHECK_GT(oldIncarnation, 0u);

    REQUIRE(lobby.host->session->kick(victimId, "testing kick"));
    lobby.drive(700);
    CHECK_FALSE(beta->session->view().connected());
    CHECK_EQ(beta->session->view().status, std::string("testing kick"));
    CHECK_FALSE(lobby.host->session->view().lobby.slots[victimId].occupied);
    CHECK_EQ(occupiedSlots(lobby.host->session->view().lobby), std::uint8_t{2});

    auto* rejoin = lobby.addClient(identity("Gamma"));
    lobby.drive(900);
    const auto view = rejoin->session->view();
    REQUIRE(view.connected());
    CHECK_EQ(view.localId, victimId);
    CHECK_EQ(lobby.host->session->view().lobby.slots[victimId].identity.name, std::string("Gamma"));
    CHECK_GT(lobby.host->session->view().lobby.slots[victimId].incarnation, oldIncarnation);
    CHECK_EQ(occupiedSlots(lobby.host->session->view().lobby), std::uint8_t{3});
}

TEST("LAN discovery advertises host metadata over loopback broadcast") {
    auto host = std::make_unique<CoopSession>();
    REQUIRE(host->host(kRealDiscoveryPort, identity("Discovery Host"), {}, 5, 1));
    auto browser = std::make_unique<CoopSession>();
    REQUIRE(browser->discover());
    std::vector<CoopSession*> all{host.get(), browser.get()};

    REQUIRE(realDriveUntil([&] { return !browser->view().games.empty(); }, 5000, all));
    realDrive(1300, all); // one more announcement round
    const auto games = browser->view().games;
    REQUIRE(!games.empty());
    // The same host answers once per interface it was pinged on (broadcast and
    // 127.0.0.1); the loopback alias must be folded into the LAN entry.
    CHECK_EQ(games.size(), std::size_t{1});
    std::set<std::uint16_t> gamePorts;
    for (const auto& game : games) {
        gamePorts.insert(game.info.gamePort);
        CHECK_EQ(game.endpoint.port, kRealDiscoveryPort);
        CHECK_EQ(game.info.gamePort, kRealDiscoveryPort);
        CHECK_EQ(game.info.serverName, std::string("Discovery Host"));
        CHECK_EQ(game.info.maxPlayers, 8);
        CHECK_EQ(game.info.playerCount, 1);
        CHECK_EQ(game.info.levelIndex, 5);
        CHECK_EQ(game.info.levelName, std::string(kLevelNames[5]));
        CHECK_EQ(game.info.protocolVersion, kProtocolVersion);
        CHECK_FALSE(game.info.inMatch); // still in the lobby
    }
    CHECK_EQ(gamePorts.size(), std::size_t{1});

    // A joiner raises the advertised player count on the next announcement.
    auto client = std::make_unique<CoopSession>();
    REQUIRE(client->join({0x7f000001u, kRealDiscoveryPort}, identity("Joiner")));
    all.push_back(client.get());
    REQUIRE(realDriveUntil([&] { return client->view().connected(); }, 5000, all));
    REQUIRE(realDriveUntil(
        [&] {
            const auto current = browser->view().games;
            return std::any_of(current.begin(), current.end(),
                [](const DiscoveredGame& game) { return game.info.playerCount == 2; });
        },
        4000, all));

    host->stop();
    client->stop();
    browser->stop();
}

TEST("custom rules propagate to every client and cap the lobby") {
    const Rules rules{6, true, false, false, false, 17};
    dftest::Lobby lobby;
    lobby.startHost(identity("Rules Host"), rules, 3, 2);
    for (int i = 0; i < 5; ++i) lobby.addClient(identity("R" + std::to_string(i)));
    lobby.drive(1500);
    for (const auto& client : lobby.clients) {
        REQUIRE(client->session->view().connected());
        CHECK(client->session->view().lobby.rules == rules);
        CHECK_EQ(client->session->view().level.levelIndex, 3);
        CHECK_EQ(client->session->view().level.difficulty, 2);
    }
    CHECK(lobby.host->session->view().lobby.rules == rules);
    CHECK_EQ(occupiedSlots(lobby.host->session->view().lobby), std::uint8_t{6});

    // Periodic lobby broadcasts keep carrying the same rules.
    lobby.drive(2400);
    for (const auto& client : lobby.clients) CHECK(client->session->view().lobby.rules == rules);

    // The custom cap (6 total) rejects the seventh player.
    auto* extra = lobby.addClient(identity("R5"));
    lobby.drive(900);
    CHECK_FALSE(extra->session->view().connected());
    CHECK_EQ(extra->session->view().status, std::string("Lobby is full"));
    CHECK_EQ(occupiedSlots(lobby.host->session->view().lobby), std::uint8_t{6});
}

TEST("reliable messages converge under loss, duplication and reordering") {
    dftest::Lobby lobby;
    lobby.sim.bus.policy = dftest::Bus::Policy{7, 11, 5, 2};
    lobby.startHost();
    for (int i = 0; i < 3; ++i) lobby.addClient(identity("L" + std::to_string(i)));
    lobby.drive(4000);
    for (const auto& client : lobby.clients) REQUIRE(client->session->view().connected());
    CHECK_EQ(occupiedSlots(lobby.host->session->view().lobby), std::uint8_t{4});

    for (int client = 0; client < 3; ++client) {
        for (int message = 0; message < 20; ++message) {
            CHECK(lobby.clients[static_cast<std::size_t>(client)]->session->send(
                ChatMessage{0, "c" + std::to_string(client) + "-" + std::to_string(message)}));
        }
    }
    lobby.drive(6000, 2);

    const auto& chat = lobby.host->session->view().chat;
    REQUIRE_EQ(chat.size(), std::size_t{60});
    for (const auto& client : lobby.clients) {
        CHECK_EQ(client->session->view().chat.size(), std::size_t{60});
    }
    // Per-sender ordering survives reordering and duplicates exactly once.
    for (int client = 0; client < 3; ++client) {
        const auto prefix = "c" + std::to_string(client) + "-";
        std::vector<std::string> texts;
        for (const auto& line : chat) {
            if (line.text.starts_with(prefix)) texts.push_back(line.text);
        }
        REQUIRE_EQ(texts.size(), std::size_t{20});
        for (int message = 0; message < 20; ++message) {
            CHECK_EQ(texts[static_cast<std::size_t>(message)], prefix + std::to_string(message));
        }
    }
    std::uint64_t retransmissions = lobby.host->session->view().traffic.retransmissions;
    for (const auto& client : lobby.clients) {
        retransmissions += client->session->view().traffic.retransmissions;
    }
    CHECK_GT(retransmissions, 0u);

    // The whole roster is still alive after the fault storm.
    lobby.drive(1200);
    CHECK_EQ(occupiedSlots(lobby.host->session->view().lobby), std::uint8_t{4});
}

TEST("a silent client times out and frees its slot") {
    dftest::Lobby lobby;
    lobby.startHost();
    auto* quiet = lobby.addClient(identity("Quiet"));
    lobby.drive(1200);
    REQUIRE(quiet->session->view().connected());
    const auto id = quiet->session->view().localId;
    CHECK(lobby.host->session->view().lobby.slots[id].occupied);

    // Unreliable traffic (the host's one-second Ping) no longer reaches the
    // client, so it never answers and its last-seen time goes stale while it
    // still acknowledges reliable lobby broadcasts.
    lobby.sim.bus.policy.dropDatagrams = true;
    std::vector<dftest::Node*> both{lobby.host.get(), quiet};
    lobby.sim.drive(10600, both);
    CHECK_FALSE(lobby.host->session->view().lobby.slots[id].occupied);
    CHECK_EQ(lobby.host->session->view().status, std::string("Quiet left: Connection timed out"));
    CHECK_EQ(occupiedSlots(lobby.host->session->view().lobby), std::uint8_t{1});

    // Once the host stops talking, the client notices the silence too.
    lobby.sim.bus.queues[quiet->game->port()].clear();
    lobby.sim.drive(11000, {quiet});
    CHECK_FALSE(quiet->session->view().connected());
    CHECK_EQ(quiet->session->view().status, std::string("Host connection timed out"));
}

TEST("joining an address with no host times out cleanly") {
    dftest::Sim sim;
    auto client = dftest::makeNode(sim.bus);
    REQUIRE(client->session->join({0x7f000001u, 42999}, identity("Lonely")));
    sim.drive(7600, {client.get()});
    const auto view = client->session->view();
    CHECK_FALSE(view.connected());
    CHECK(view.status == "Reliable delivery timed out" || view.status == "Join timed out");
    CHECK_EQ(view.localId, kNoPlayer);
}

TEST("protocol v2 lobby workflow keeps profiles, readiness and rules live until start") {
    dftest::Lobby lobby;
    lobby.startHost(identity("Host"), {}, 0, 1);
    for (int i = 0; i < 7; ++i) lobby.addClient(identity("C" + std::to_string(i + 1)));
    lobby.drive(1500);
    for (const auto& client : lobby.clients) REQUIRE(client->session->view().connected());

    const auto hostView = lobby.host->session->view();
    CHECK_FALSE(hostView.lobby.inMatch);
    CHECK_FALSE(hostView.matchJoined);
    CHECK_EQ(hostView.level.sessionGeneration, 1u);
    CHECK(hostView.lobby.slots[kHostId].lobbyReady); // the host is always ready
    for (const auto& client : lobby.clients) {
        CHECK_FALSE(client->session->view().lobby.inMatch);
        CHECK_FALSE(client->session->view().matchJoined);
        CHECK_EQ(client->session->view().level.sessionGeneration, 1u);
    }

    // Profile edits are live and reach the host and every peer.
    for (int i = 0; i < 7; ++i) {
        const auto sprite = static_cast<std::uint8_t>((i + 1) % kSprites.size());
        const Color color{static_cast<std::uint8_t>(10 * i), static_cast<std::uint8_t>(20 + i),
                          static_cast<std::uint8_t>(30 + i)};
        CHECK(lobby.clients[static_cast<std::size_t>(i)]->session->updateProfile(
            identity("P" + std::to_string(i + 1), sprite, color)));
    }
    lobby.drive(700);
    for (int i = 0; i < 7; ++i) {
        const auto id = lobby.clients[static_cast<std::size_t>(i)]->session->view().localId;
        const auto expectedName = "P" + std::to_string(i + 1);
        const auto expectedSprite = static_cast<std::uint8_t>((i + 1) % kSprites.size());
        CHECK_EQ(lobby.host->session->view().lobby.slots[id].identity.name, std::string(expectedName));
        CHECK_EQ(lobby.host->session->view().lobby.slots[id].identity.sprite, expectedSprite);
        for (const auto& client : lobby.clients) {
            CHECK_EQ(client->session->view().lobby.slots[id].identity.name, std::string(expectedName));
            CHECK_EQ(client->session->view().lobby.slots[id].identity.sprite, expectedSprite);
        }
    }

    // Invalid profile edits are refused before anything is sent.
    CHECK_FALSE(lobby.clients[0]->session->updateProfile(identity("")));
    auto badSprite = identity("Bad", 0);
    badSprite.sprite = static_cast<std::uint8_t>(kSprites.size());
    CHECK_FALSE(lobby.clients[0]->session->updateProfile(badSprite));
    CHECK_FALSE(lobby.host->session->updateProfile(identity(""))); // host refusal path
    CHECK_EQ(lobby.host->session->view().lobby.slots[kHostId].identity.name, std::string("Host"));

    // Readiness toggles are live both ways.
    for (const auto& client : lobby.clients) CHECK(client->session->setLobbyReady(true));
    lobby.drive(600);
    for (const auto& client : lobby.clients) {
        CHECK(lobby.host->session->view().lobby.slots[client->session->view().localId].lobbyReady);
    }
    const auto toggledId = lobby.clients[2]->session->view().localId;
    CHECK(lobby.clients[2]->session->setLobbyReady(false));
    lobby.drive(400);
    CHECK_FALSE(lobby.host->session->view().lobby.slots[toggledId].lobbyReady);
    CHECK(lobby.clients[2]->session->setLobbyReady(true));
    lobby.drive(500);
    CHECK(lobby.host->session->view().lobby.slots[toggledId].lobbyReady);

    // The host updates rules, mission and difficulty live.
    const Rules liveRules{8, true, true, false, true, 6};
    REQUIRE(lobby.host->session->updateLobbyConfig(liveRules, 9, 2));
    lobby.drive(700);
    CHECK(lobby.host->session->view().lobby.rules == liveRules);
    CHECK_EQ(lobby.host->session->view().lobby.levelIndex, 9);
    CHECK_EQ(lobby.host->session->view().lobby.difficulty, 2);
    CHECK_EQ(lobby.host->session->view().level.levelIndex, 9);
    CHECK_EQ(lobby.host->session->view().level.levelName, std::string(kLevelNames[9]));
    CHECK_EQ(lobby.host->session->view().level.sessionGeneration, 1u); // config only
    for (const auto& client : lobby.clients) {
        CHECK(client->session->view().lobby.rules == liveRules);
        CHECK_EQ(client->session->view().lobby.levelIndex, 9);
        CHECK_EQ(client->session->view().level.levelIndex, 9);
        CHECK_EQ(client->session->view().level.levelName, std::string(kLevelNames[9]));
        CHECK_EQ(client->session->view().level.sessionGeneration, 1u);
    }

    // A rule set that would drop connected players is ignored, and malformed
    // configurations never even leave the host.
    CHECK(lobby.host->session->updateLobbyConfig(Rules{2, false, false, false, false, 3}, 0, 0));
    lobby.drive(400);
    CHECK(lobby.host->session->view().lobby.rules == liveRules);
    CHECK_EQ(lobby.host->session->view().lobby.levelIndex, 9);
    CHECK_FALSE(lobby.host->session->updateLobbyConfig(Rules{}, static_cast<std::uint8_t>(kLevelNames.size()), 1));
    CHECK_FALSE(lobby.host->session->updateLobbyConfig(Rules{}, 0, 3));

    // Only the host may drive match control.
    CHECK_FALSE(lobby.clients[0]->session->startMatch());
    CHECK_FALSE(lobby.clients[0]->session->returnToLobby());
    CHECK_FALSE(lobby.host->session->joinMatch());

    // A soft start is blocked while one player is not ready.
    CHECK(lobby.clients[4]->session->setLobbyReady(false));
    lobby.drive(400);
    CHECK(lobby.host->session->startMatch(false));
    lobby.drive(700);
    CHECK_FALSE(lobby.host->session->view().lobby.inMatch);
    CHECK_EQ(lobby.host->session->view().level.sessionGeneration, 1u);

    // With everyone ready the same call transitions the whole lobby.
    CHECK(lobby.clients[4]->session->setLobbyReady(true));
    lobby.drive(500);
    CHECK(lobby.host->session->startMatch(false));
    lobby.drive(900);
    CHECK(lobby.host->session->view().lobby.inMatch);
    CHECK(lobby.host->session->view().matchJoined);
    CHECK_EQ(lobby.host->session->view().level.sessionGeneration, 2u);
    CHECK_EQ(lobby.host->session->view().level.levelIndex, 9);
    for (const auto& client : lobby.clients) {
        CHECK(client->session->view().lobby.inMatch);
        CHECK(client->session->view().matchJoined);
        CHECK_EQ(client->session->view().level.sessionGeneration, 2u);
        CHECK_EQ(client->session->view().level.levelIndex, 9);
    }
}

TEST("discovery reports lobby then match status and folds loopback aliases") {
    dftest::Sim sim;
    auto host = dftest::makeNode(sim.bus);
    auto browser = dftest::makeNode(sim.bus);
    REQUIRE(host->session->host(kGamePort, identity("Alias Host"), {}, 4, 1));
    // The host answers on the interface the ping arrived on; the browser pings
    // both broadcast and loopback, so it sees two aliases for one game.
    host->discovery->sourceIp = [](Endpoint to) {
        return to.ip == dftest::kLoopbackIp ? dftest::kLoopbackIp : 0xC0A8010Au;
    };
    browser->discovery->sourceIp = [](Endpoint to) {
        return to.ip == 0xFFFFFFFFu ? 0xC0A8010Au : dftest::kLoopbackIp;
    };
    REQUIRE(browser->session->discover());
    std::vector<dftest::Node*> all{host.get(), browser.get()};
    sim.drive(1600, all);
    REQUIRE_EQ(browser->session->view().games.size(), std::size_t{1});
    {
        const auto view = browser->session->view();
        const auto& game = view.games.front();
        CHECK_EQ(game.endpoint.ip, 0xC0A8010Au); // LAN entry wins over 127.0.0.1
        CHECK_EQ(game.endpoint.port, kGamePort);
        CHECK_EQ(game.info.gamePort, kGamePort);
        CHECK_EQ(game.info.serverName, std::string("Alias Host"));
        CHECK_EQ(game.info.levelIndex, 4);
        CHECK_EQ(game.info.protocolVersion, kProtocolVersion);
        CHECK_FALSE(game.info.inMatch);
    }

    // Starting a match flips the advertised status without adding an entry.
    REQUIRE(host->session->startMatch(true));
    sim.drive(2600, all);
    REQUIRE_EQ(browser->session->view().games.size(), std::size_t{1});
    CHECK(browser->session->view().games.front().info.inMatch);
    CHECK_EQ(browser->session->view().games.front().endpoint.ip, 0xC0A8010Au);
}

TEST("late drop-in sees an active match but only enters after joinMatch") {
    dftest::Lobby lobby;
    lobby.startHost(identity("Host"));
    auto* early = lobby.addClient(identity("Early"));
    lobby.drive(900);
    REQUIRE(early->session->view().connected());
    REQUIRE(lobby.host->session->startMatch(true)); // force: Early is not ready
    lobby.drive(800);
    REQUIRE(lobby.host->session->view().lobby.inMatch);
    REQUIRE(early->session->view().lobby.inMatch);
    REQUIRE(early->session->view().matchJoined);
    CHECK_EQ(early->session->view().level.sessionGeneration, 2u);

    auto* late = lobby.addClient(identity("Late"));
    lobby.drive(900);
    REQUIRE(late->session->view().connected());
    const auto firstView = late->session->view();
    CHECK(firstView.lobby.inMatch);            // the session is in a match
    CHECK_FALSE(firstView.matchJoined);        // but this guest has not joined it
    CHECK_EQ(firstView.level.sessionGeneration, 2u);
    CHECK_EQ(firstView.level.levelIndex, 0);
    CHECK_EQ(occupiedSlots(lobby.host->session->view().lobby), std::uint8_t{3});

    // Gameplay traffic from a guest that has not entered the match is dropped.
    PlayerState earlyState;
    earlyState.seq = 1;
    earlyState.timestampMs = 5000;
    earlyState.pos = {fixed(11), 0, 0};
    earlyState.health = 42;
    earlyState.flags = static_cast<std::uint8_t>(Alive | InLevel);
    CHECK(late->session->send(earlyState));
    lobby.drive(400);
    const auto lateId = late->session->view().localId;
    CHECK_EQ(lobby.host->session->view().lobby.slots[lateId].health, static_cast<std::uint16_t>(100));

    // Chat is still allowed while waiting in the lobby.
    CHECK(late->session->send(ChatMessage{0, "joining soon"}));
    lobby.drive(400);
    REQUIRE(!lobby.host->session->view().chat.empty());
    CHECK_EQ(lobby.host->session->view().chat.back().text, std::string("joining soon"));
    CHECK(early->session->view().matchJoined);

    // Entering the match unlocks the state stream.
    REQUIRE(late->session->joinMatch());
    lobby.drive(500);
    CHECK(late->session->view().matchJoined);
    earlyState.seq = 2;
    earlyState.health = 42;
    CHECK(late->session->send(earlyState));
    lobby.drive(600);
    CHECK_EQ(lobby.host->session->view().lobby.slots[lateId].health, static_cast<std::uint16_t>(42));
    CHECK_EQ(early->session->view().lobby.slots[lateId].health, static_cast<std::uint16_t>(42));
}

TEST("returning to the lobby clears readiness and allows a fresh match") {
    dftest::Lobby lobby;
    lobby.startHost(identity("Host"));
    lobby.addClient(identity("A"));
    lobby.addClient(identity("B"));
    lobby.drive(1300);
    for (const auto& client : lobby.clients) REQUIRE(client->session->view().connected());
    for (const auto& client : lobby.clients) CHECK(client->session->setLobbyReady(true));
    lobby.drive(600);
    REQUIRE(lobby.host->session->startMatch());
    lobby.drive(900);
    const auto generation = lobby.host->session->view().level.sessionGeneration;
    REQUIRE_EQ(generation, 2u);
    for (const auto& client : lobby.clients) CHECK(client->session->view().matchJoined);

    REQUIRE(lobby.host->session->returnToLobby());
    lobby.drive(900);
    const auto hostView = lobby.host->session->view();
    CHECK_FALSE(hostView.lobby.inMatch);
    CHECK_FALSE(hostView.matchJoined);
    CHECK_EQ(hostView.level.sessionGeneration, generation + 1);
    CHECK(hostView.lobby.slots[kHostId].lobbyReady);
    for (const auto& client : lobby.clients) {
        const auto view = client->session->view();
        CHECK_FALSE(view.lobby.inMatch);
        CHECK_FALSE(view.matchJoined);
        CHECK_FALSE(view.lobby.slots[view.localId].lobbyReady); // reset for the next match
        CHECK_EQ(view.level.sessionGeneration, generation + 1);
    }

    // A soft start is blocked again until every guest re-readies.
    CHECK(lobby.host->session->startMatch(false));
    lobby.drive(700);
    CHECK_FALSE(lobby.host->session->view().lobby.inMatch);
    for (const auto& client : lobby.clients) CHECK(client->session->setLobbyReady(true));
    lobby.drive(500);
    CHECK(lobby.host->session->startMatch(false));
    lobby.drive(900);
    CHECK(lobby.host->session->view().lobby.inMatch);
    CHECK_EQ(lobby.host->session->view().level.sessionGeneration, generation + 2);
    for (const auto& client : lobby.clients) {
        CHECK(client->session->view().lobby.inMatch);
        CHECK(client->session->view().matchJoined);
        CHECK_EQ(client->session->view().level.sessionGeneration, generation + 2);
    }
}

TEST("mission complete ready vote advances immediately when all ready, after 30s at >=50%, and returns to lobby after Arc Hammer") {
    dftest::Lobby lobby;
    lobby.startHost(identity("Host"), {}, 0, 1);
    lobby.addClient(identity("P2"));
    lobby.addClient(identity("P3"));
    lobby.addClient(identity("P4"));
    lobby.drive(1400);
    for (const auto& c : lobby.clients) REQUIRE(c->session->view().connected());
    REQUIRE(lobby.host->session->startMatch(true));
    lobby.drive(900);
    REQUIRE_EQ(lobby.host->session->view().level.levelIndex, 0);

    // Host reports mission 0 complete: all 4 players start unready, no countdown yet.
    REQUIRE(lobby.host->session->reportMissionComplete());
    lobby.drive(500);
    CHECK(lobby.host->session->view().lobby.missionComplete);
    CHECK_EQ(lobby.host->session->view().lobby.advanceCountdownSec, 0);
    for (const auto& c : lobby.clients) CHECK(c->session->view().lobby.missionComplete);

    // 1 of 4 ready (< 50%): countdown must NOT start even after 35s.
    CHECK(lobby.clients[0]->session->setLobbyReady(true));
    lobby.drive(35000);
    CHECK_EQ(lobby.host->session->view().level.levelIndex, 0);
    CHECK_EQ(lobby.host->session->view().lobby.advanceCountdownSec, 0);

    // 2 of 4 ready (50%): 30s countdown starts!
    CHECK(lobby.host->session->setLobbyReady(true));
    lobby.drive(600);
    CHECK_GT(lobby.host->session->view().lobby.advanceCountdownSec, 25);
    CHECK_LE(lobby.host->session->view().lobby.advanceCountdownSec, 30);

    // Dropping back to 1 of 4 cancels the countdown.
    CHECK(lobby.host->session->setLobbyReady(false));
    lobby.drive(600);
    CHECK_EQ(lobby.host->session->view().lobby.advanceCountdownSec, 0);

    // Re-reaching 2 of 4 starts a fresh 30s countdown; advancing 31s transitions everyone to Mission 1!
    CHECK(lobby.host->session->setLobbyReady(true));
    lobby.drive(31000);
    CHECK(lobby.host->session->view().lobby.inMatch);
    CHECK_FALSE(lobby.host->session->view().lobby.missionComplete);
    CHECK_EQ(lobby.host->session->view().lobby.advanceCountdownSec, 0);
    CHECK_EQ(lobby.host->session->view().level.levelIndex, 1);
    for (const auto& c : lobby.clients) {
        CHECK(c->session->view().lobby.inMatch);
        CHECK_EQ(c->session->view().level.levelIndex, 1);
    }

    // All 4 players ready on Mission 1 -> immediate advance to Mission 2 without waiting 30s.
    REQUIRE(lobby.host->session->reportMissionComplete());
    lobby.drive(400);
    CHECK(lobby.host->session->setLobbyReady(true));
    for (const auto& c : lobby.clients) CHECK(c->session->setLobbyReady(true));
    lobby.drive(700);
    CHECK(lobby.host->session->view().lobby.inMatch);
    CHECK_EQ(lobby.host->session->view().level.levelIndex, 2);
    for (const auto& c : lobby.clients) CHECK_EQ(c->session->view().level.levelIndex, 2);

    // Last campaign level (Arc Hammer, index 13): completing the ready vote returns everyone to the lobby!
    REQUIRE(lobby.host->session->changeLevel(13, 1));
    lobby.drive(700);
    REQUIRE_EQ(lobby.host->session->view().level.levelIndex, 13);
    REQUIRE(lobby.host->session->reportMissionComplete());
    lobby.drive(400);
    CHECK(lobby.host->session->setLobbyReady(true));
    for (const auto& c : lobby.clients) CHECK(c->session->setLobbyReady(true));
    lobby.drive(800);
    CHECK_FALSE(lobby.host->session->view().lobby.inMatch);
    CHECK_FALSE(lobby.host->session->view().lobby.missionComplete);
    CHECK(lobby.host->session->view().lobby.campaignEnded);
    for (const auto& c : lobby.clients) {
        CHECK_FALSE(c->session->view().lobby.inMatch);
        CHECK_FALSE(c->session->view().matchJoined);
        CHECK(c->session->view().lobby.campaignEnded);
    }
}

TEST("a cutscene is skipped only when everyone watching it asks") {
    dftest::Lobby lobby;
    lobby.startHost(identity("Host"), {}, 0, 1);
    lobby.addClient(identity("P2"));
    lobby.addClient(identity("P3"));
    lobby.drive(1400);
    auto& host = *lobby.host->session;
    auto& second = *lobby.clients[0]->session;
    auto& third = *lobby.clients[1]->session;
    REQUIRE(host.startMatch(true));
    lobby.drive(900);

    const auto expect = [&](std::uint16_t cutscene, int ready, int watching) {
        for (auto* session : {&host, &second, &third}) {
            const auto tally = skipTally(session->view().lobby, cutscene);
            CHECK_EQ(tally.ready, ready);
            CHECK_EQ(tally.watching, watching);
        }
    };
    CHECK(host.setCutscene(100, false));
    CHECK(second.setCutscene(100, false));
    CHECK(third.setCutscene(100, true));
    lobby.drive(600);
    expect(100, 1, 3);
    CHECK(host.setCutscene(100, true));
    CHECK(second.setCutscene(0, false)); // has cutscenes turned off: no longer counted
    lobby.drive(600);
    expect(100, 2, 2);

    // It also works for the ending, which plays once the match is over.
    REQUIRE(host.returnToLobby());
    lobby.drive(900);
    CHECK(host.setCutscene(1450, true));
    CHECK(second.setCutscene(1450, true));
    CHECK(third.setCutscene(1450, false));
    lobby.drive(600);
    expect(1450, 2, 3);
}

TEST("custom campaigns and mission lists chain to the end, then return to the lobby") {
    dftest::Lobby lobby;
    lobby.startHost(identity("Host"), {}, 0, 1);
    lobby.addClient(identity("P2"));
    lobby.drive(1400);
    auto& host = *lobby.host->session;
    auto& client = *lobby.clients[0]->session;
    const auto finish = [&] {
        REQUIRE(host.reportMissionComplete());
        lobby.drive(400);
        CHECK(host.setLobbyReady(true));
        CHECK(client.setLobbyReady(true));
        lobby.drive(900);
    };
    const auto expect = [&](std::uint8_t level, const MapRef& map) {
        for (auto* session : {&host, &client}) {
            CHECK(session->view().lobby.inMatch);
            CHECK_EQ(session->view().level.levelIndex, level);
            CHECK(session->view().level.map == map);
        }
    };
    const auto expectLobby = [&] {
        for (auto* session : {&host, &client}) {
            CHECK_FALSE(session->view().lobby.inMatch);
            CHECK_FALSE(session->view().lobby.campaignEnded);
        }
    };
    MapRef campaign{"CAMP", 100, {}, 0b11};
    campaign.hash[0] = 1;
    MapRef single{"ONE", 100, {}, 0b1};
    single.hash[0] = 2;

    // A two mission custom campaign.
    REQUIRE(host.updateLobbyConfig(Rules{}, 0, 1, campaign));
    lobby.drive(400);
    REQUIRE(host.startMatch(true));
    lobby.drive(900);
    expect(0, campaign);
    finish();
    expect(1, campaign);
    finish();
    expectLobby();

    // A single custom map and the Vault level go straight back.
    for (const auto& [level, map] : {std::pair<std::uint8_t, MapRef>{0, single}, {kAvengerLevelIndex, MapRef{}}}) {
        REQUIRE(host.updateLobbyConfig(Rules{}, level, 1, map));
        lobby.drive(400);
        REQUIRE(host.startMatch(true));
        lobby.drive(900);
        expect(level, map);
        finish();
        expectLobby();
    }

    // The host's own list, in its order, with a repeated mission.
    Playlist list;
    list.add({0, single});
    list.add({4, {}});
    list.add({4, {}});
    list.add({1, campaign});
    REQUIRE(host.updateLobbyConfig(Rules{}, 0, 1, {}, list));
    lobby.drive(400);
    CHECK(client.view().lobby.playlist == list);
    CHECK(client.view().lobby.map == single);
    REQUIRE(host.startMatch(true));
    lobby.drive(900);
    expect(0, single);
    finish();
    expect(4, {});
    CHECK_EQ(client.view().lobby.playlistIndex, 1);
    // The host can also move on without waiting for a vote.
    CHECK(requiredMaps(client.view().lobby).size() == 2);
    finish();
    expect(4, {});
    CHECK_EQ(client.view().lobby.playlistIndex, 2);
    finish();
    expect(1, campaign);
    finish();
    expectLobby();
    // Ready to play the list again from the top.
    CHECK_EQ(host.view().lobby.playlistIndex, 0);
    CHECK(host.view().lobby.map == single);

    CHECK_FALSE(host.advanceMission()); // not in a match
    REQUIRE(host.startMatch(true));
    lobby.drive(900);
    CHECK(host.advanceMission());
    lobby.drive(900);
    expect(4, {});
    CHECK_EQ(client.view().lobby.playlistIndex, 1);

    // A map outside the list, chosen mid-match, is still one the guests need.
    MapRef extra{"EXTRA", 100, {}, 0b1};
    extra.hash[0] = 9;
    REQUIRE(host.changeLevel(0, 1, extra));
    lobby.drive(900);
    CHECK_EQ(requiredMaps(client.view().lobby).size(), std::size_t{3});
}

DFTEST_MAIN

TEST("a few seconds of network stall do not drop a player") {
    dftest::Sim sim;
    auto host = dftest::makeNode(sim.bus);
    auto client = dftest::makeNode(sim.bus);
    REQUIRE(host->session->host(42800, identity("Host"), {}, 0, 1, false));
    REQUIRE(client->session->join({0x7f000001u, 42800}, identity("Guest")));
    sim.drive(500, {host.get(), client.get()});
    REQUIRE(client->session->view().connected());

    // The guest goes silent while the host has a reliable message waiting for it.
    host->session->send(ChatMessage{0, "still there?"});
    sim.drive(4000, {host.get()});
    CHECK_EQ(occupiedSlots(host->session->view().lobby), std::uint8_t{2});
    sim.drive(1000, {host.get(), client.get()});
    CHECK_EQ(occupiedSlots(host->session->view().lobby), std::uint8_t{2});
    CHECK(client->session->view().connected());
}
