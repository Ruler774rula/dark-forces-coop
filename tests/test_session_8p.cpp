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
    }
    CHECK_EQ(host->view().mode, SessionMode::hosting);
    CHECK_EQ(host->view().localId, kHostId);
    CHECK_EQ(occupiedSlots(host->view().lobby), std::uint8_t{8});
    CHECK_EQ(host->view().lobby.slots[kHostId].identity.name, std::string("Host"));

    // Every client publishes a PlayerState; the host and all peers converge.
    for (int i = 0; i < 7; ++i) {
        PlayerState state;
        state.seq = 1;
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
        CHECK_EQ(session->view().level.sessionGeneration, 2u);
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
    // The same host may answer once per local interface it was pinged on
    // (broadcast address and 127.0.0.1). Every alias must describe the same
    // game port and metadata; see the discovery duplicate finding in the report.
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
    lobby.sim.drive(7600, both);
    CHECK_FALSE(lobby.host->session->view().lobby.slots[id].occupied);
    CHECK_EQ(lobby.host->session->view().status, std::string("Quiet left: Connection timed out"));
    CHECK_EQ(occupiedSlots(lobby.host->session->view().lobby), std::uint8_t{1});

    // Once the host stops talking, the client notices the silence too.
    lobby.sim.bus.queues[quiet->game->port()].clear();
    lobby.sim.drive(8000, {quiet});
    CHECK_FALSE(quiet->session->view().connected());
    CHECK_EQ(quiet->session->view().status, std::string("Host connection timed out"));
}

TEST("joining an address with no host times out cleanly") {
    dftest::Sim sim;
    auto client = dftest::makeNode(sim.bus);
    REQUIRE(client->session->join({0x7f000001u, 42999}, identity("Lonely")));
    sim.drive(3000, {client.get()});
    const auto view = client->session->view();
    CHECK_FALSE(view.connected());
    CHECK(view.status == "Reliable delivery timed out" || view.status == "Join timed out");
    CHECK_EQ(view.localId, kNoPlayer);
}

DFTEST_MAIN
