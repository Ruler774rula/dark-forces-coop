// Wire protocol tests: every message variant round-trips, and adversarial
// input (truncation, corruption, out-of-range values, random noise) is always
// rejected without crashing or throwing.
#include "test_framework.h"

#include "net/protocol.h"

#include <array>
#include <cstdint>
#include <optional>
#include <random>
#include <span>
#include <string>
#include <utility>
#include <variant>
#include <vector>

using namespace df::net;

namespace {

std::int32_t fixed(int value) { return static_cast<std::int32_t>(value * 65536); }

Identity ident(std::string name, std::uint8_t sprite = 3, Color color = {1, 2, 3}) {
    return {std::move(name), sprite, color};
}

Slot slot(std::uint8_t index) {
    Slot value;
    value.occupied = true;
    value.ready = (index % 2) != 0;
    value.alive = true;
    value.identity = ident("Player " + std::to_string(index), static_cast<std::uint8_t>(index % kSprites.size()),
                           {static_cast<std::uint8_t>(index), 10, 20});
    value.incarnation = 100 + index;
    value.health = static_cast<std::uint16_t>(100 + index);
    value.shields = static_cast<std::uint16_t>(index * 10);
    value.pingMs = static_cast<std::uint16_t>(index * 5);
    value.lobbyReady = (index % 3) != 0; // every bool pattern is covered
    return value;
}

LobbyState fullLobby() {
    LobbyState lobby;
    lobby.rules = {8, true, false, true, false, 17};
    lobby.inMatch = true;
    lobby.levelIndex = 13;
    lobby.difficulty = 2;
    for (std::size_t i = 0; i < kMaxPlayers; ++i) lobby.slots[i] = slot(static_cast<std::uint8_t>(i));
    return lobby;
}

// One occupied host slot, so both the match flag and the per-slot lobby flag can
// be located by diffing two encodings.
LobbyState lobbyWith(bool inMatch, bool lobbyReady) {
    LobbyState lobby;
    lobby.rules = {};
    lobby.inMatch = inMatch;
    lobby.slots[kHostId] = slot(kHostId);
    lobby.slots[kHostId].lobbyReady = lobbyReady;
    return lobby;
}

EnemySnapshot enemySnapshot(std::size_t count) {
    EnemySnapshot snapshot;
    snapshot.seq = 4242;
    snapshot.timestampMs = 987654;
    snapshot.enemies.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        EnemyState enemy;
        enemy.enemyNetId = static_cast<std::uint32_t>(1000 + i);
        enemy.pos = {static_cast<Fixed>(i * 65536), static_cast<Fixed>(-i * 32768), static_cast<Fixed>(i)};
        enemy.yaw = static_cast<Angle>((i * 300) % 16384);
        enemy.sectorId = static_cast<std::int32_t>(i) - 24;
        enemy.animState = static_cast<std::uint8_t>(i % 7);
        enemy.frame = static_cast<std::uint8_t>(i % 13);
        enemy.hp = static_cast<std::uint16_t>(i % 100);
        enemy.flags = static_cast<std::uint8_t>(i % 4);
        snapshot.enemies.push_back(enemy);
    }
    return snapshot;
}

ElevatorSync elevatorSync(std::size_t count) {
    ElevatorSync sync;
    sync.elevators.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
        sync.elevators.push_back({static_cast<std::int32_t>(i),
                                  static_cast<Fixed>(static_cast<std::int32_t>(i) * 0x10000 - 0x200000),
                                  static_cast<std::uint8_t>(i % 4)});
    }
    return sync;
}

PlayerState playerState(std::uint8_t playerId = 7) {
    PlayerState state;
    state.playerId = playerId;
    state.flags = static_cast<std::uint8_t>(Alive | Firing | InLevel);
    state.weaponId = 4;
    state.animState = 3;
    state.seq = 424242;
    state.timestampMs = 0x00ABCDEFu;
    state.incarnation = 0x01020304u;
    state.pos = {fixed(-12), fixed(34), fixed(56)};
    state.vel = {fixed(1), fixed(-2), fixed(3)};
    state.yaw = 16383;
    state.pitch = 1234;
    state.sectorId = 77;
    state.health = 88;
    state.shields = 45;
    return state;
}

// One representative packet per variant, in declaration order.
std::vector<std::pair<const char*, Packet>> samples() {
    std::vector<std::pair<const char*, Packet>> list;
    const auto add = [&](const char* name, auto message) {
        list.emplace_back(name, Packet{0x01020304u, Message{std::move(message)}});
    };
    add("DiscoveryPing", DiscoveryPing{0xDEADBEEF});
    add("DiscoveryPong", DiscoveryPong{0x11223344, 2, 28000, 13, 8, 8, "Host Server", "Arc Hammer", true});
    add("JoinRequest", JoinRequest{0xA1B2C3D4, ident("Alice", 2, {10, 20, 30})});
    add("JoinAccept", JoinAccept{0x55667788, 7});
    add("JoinReject", JoinReject{0x99AABBCC, "Lobby is full"});
    add("Disconnect", Disconnect{"goodbye"});
    add("Kick", Kick{"Removed by host"});
    add("Ping", Ping{0xCAFEBABE});
    add("Pong", Pong{0xCAFEBABE});
    add("LobbyState", fullLobby());
    add("LevelChange", LevelChange{13, 2, 0xAABBCCDDu, "Arc Hammer"});
    add("PlayerState", playerState());
    add("WorldInfEvent", WorldInfEvent{3, 2, 10, 20, 30, 7, 5});
    add("ElevatorSync", elevatorSync(kMaxElevators));
    add("ItemKeyGoalEvent", ItemKeyGoalEvent{5, ItemKind::Key, 0x17, 3, 9});
    add("EnemySnapshot", enemySnapshot(kMaxEnemies));
    add("EnemyDamageEvent", EnemyDamageEvent{2, 5, 99, 13, {fixed(1), fixed(2), fixed(3)}, true});
    add("ProjectileSpawnEvent",
        ProjectileSpawnEvent{4, 2, {fixed(1), fixed(2), fixed(3)}, {fixed(-1), 0, fixed(1)}, fixed(9), 21});
    add("ExplosionEvent", ExplosionEvent{1, 3, {fixed(4), fixed(5), fixed(6)}, 12});
    add("PlayerCombatEvent", PlayerCombatEvent{1, kNoPlayer, 50, true, {fixed(7), fixed(8), fixed(9)}, 8});
    add("ChatMessage", ChatMessage{6, "hello coop"});
    add("ReadyState", ReadyState{true});
    add("SetLobbyReady", SetLobbyReady{true});
    add("UpdateProfile", UpdateProfile{ident("Bob", 2, {7, 8, 9})});
    add("UpdateLobbyConfig", UpdateLobbyConfig{Rules{8, true, false, true, false, 12}, 11, 2});
    add("StartMatch", StartMatch{true});
    add("ReturnToLobby", ReturnToLobby{});
    add("JoinMatch", JoinMatch{});
    add("CutsceneState", CutsceneState{1450, true});
    return list;
}

template<class T>
std::optional<T> roundTrip(const T& message, std::uint32_t generation = 0x01020304u) {
    const Packet packet{generation, message};
    const auto bytes = encode(packet);
    ++dftest::state().checks;
    if (bytes.empty()) {
        dftest::reportFailure(__FILE__, __LINE__, "encode produced no bytes");
        return std::nullopt;
    }
    const auto decoded = decode(bytes);
    ++dftest::state().checks;
    if (!decoded) {
        dftest::reportFailure(__FILE__, __LINE__, "decode rejected its own encoding");
        return std::nullopt;
    }
    CHECK_EQ(decoded->generation, generation);
    const auto* value = std::get_if<T>(&decoded->message);
    ++dftest::state().checks;
    if (!value) {
        dftest::reportFailure(__FILE__, __LINE__, "decoded into the wrong variant alternative");
        return std::nullopt;
    }
    CHECK_EQ(encode(*decoded), bytes); // canonical re-encoding
    return *value;
}

std::vector<std::uint8_t> encoded(const Message& message, std::uint32_t generation = 7) {
    const auto bytes = encode({generation, message});
    ++dftest::state().checks;
    if (bytes.empty()) dftest::reportFailure(__FILE__, __LINE__, "reference message failed to encode");
    return bytes;
}

void expectIdentity(const Identity& actual, const Identity& expected) {
    CHECK_EQ(actual.name, expected.name);
    CHECK_EQ(actual.sprite, expected.sprite);
    CHECK_EQ(actual.color, expected.color);
    CHECK_EQ(actual.character, expected.character);
}

void expectVec(const Vec3& actual, const Vec3& expected) {
    CHECK_EQ(actual.x, expected.x);
    CHECK_EQ(actual.y, expected.y);
    CHECK_EQ(actual.z, expected.z);
}

// Byte position of the first difference between two encodings of the same
// message. Comparing "flag off" against "flag on" keeps the wire layout in the
// test without hard-coding offsets that move as the protocol grows.
std::size_t firstDifference(const std::vector<std::uint8_t>& a, const std::vector<std::uint8_t>& b) {
    REQUIRE_EQ(a.size(), b.size());
    for (std::size_t i = 0; i < a.size(); ++i) {
        if (a[i] != b[i]) return i;
    }
    dftest::reportFailure(__FILE__, __LINE__, "encodings do not differ");
    return a.size();
}

} // namespace

// Byte offsets below assume the 11-byte packet header: magic(4) version(2)
// kind(1) generation(4). Each hostile value must be rejected by the decoder.
#define EXPECT_REJECT_AT(bytesValue, offset, value)                                          \
    do {                                                                                     \
        auto dftest_copy = (bytesValue);                                                     \
        dftest_copy[(offset)] = (value);                                                     \
        ++::dftest::state().checks;                                                          \
        if (::df::net::decode(dftest_copy)) {                                                \
            ::dftest::reportFailure(__FILE__, __LINE__,                                      \
                "accepted byte " #offset " = " #value " in " #bytesValue);                   \
        }                                                                                    \
    } while (false)

#define EXPECT_ACCEPT_AT(bytesValue, offset, value)                                          \
    do {                                                                                     \
        auto dftest_copy = (bytesValue);                                                     \
        dftest_copy[(offset)] = (value);                                                     \
        ++::dftest::state().checks;                                                          \
        if (!::df::net::decode(dftest_copy)) {                                               \
            ::dftest::reportFailure(__FILE__, __LINE__,                                      \
                "rejected legal byte " #offset " = " #value " in " #bytesValue);             \
        }                                                                                    \
    } while (false)

TEST("protocol constants and variant completeness") {
    CHECK_EQ(kMaxPlayers, std::size_t{8});
    CHECK_EQ(kMaxEnemies, std::size_t{48});
    CHECK_EQ(kMaxElevators, std::size_t{64});
    CHECK_EQ(kMaxPacket, std::size_t{1536});
    CHECK_EQ(kMaxName, std::size_t{32});
    CHECK_EQ(kMaxChat, std::size_t{160});
    CHECK_EQ(kProtocolVersion, std::uint16_t{DF_VERSION_CODE});
    CHECK_GE(kProtocolVersion, std::uint16_t{300}); // 0.2.0 and older sent 3
    CHECK_EQ(kGamePort, std::uint16_t{27015});
    CHECK_EQ(kDiscoveryPort, std::uint16_t{27016});
    CHECK_EQ(kHostId, std::uint8_t{0});
    CHECK_EQ(kNoPlayer, std::uint8_t{255});
    CHECK_EQ(kSprites.size(), std::size_t{4});
    CHECK_EQ(kLevelNames.size(), std::size_t{15});
    CHECK_EQ(std::variant_size_v<Message>, std::size_t{29});
    CHECK_EQ(samples().size(), std::variant_size_v<Message>);
    static_assert(std::variant_size_v<Message> == 29, "one sample per message variant");
}

TEST("every message variant round-trips and re-encodes canonically") {
    for (const auto& [name, packet] : samples()) {
        const auto bytes = encode(packet);
        CHECK_MSG(!bytes.empty(), name);
        const auto decoded = decode(bytes);
        ++dftest::state().checks;
        if (!decoded) {
            dftest::reportFailure(__FILE__, __LINE__, std::string("decode failed for ") + name);
            continue;
        }
        CHECK_MSG(decoded->message.index() == packet.message.index(), name);
        CHECK_MSG(encode(*decoded) == bytes, name);
    }
}

TEST("discovery and join messages round-trip field by field") {
    const auto ping = roundTrip(DiscoveryPing{0xDEADBEEF});
    REQUIRE(ping.has_value());
    CHECK_EQ(ping->nonce, 0xDEADBEEFu);

    const auto pong = roundTrip(DiscoveryPong{0x11223344, 2, 28000, 13, 8, 8, "Host Server", "Arc Hammer", true});
    REQUIRE(pong.has_value());
    CHECK_EQ(pong->nonce, 0x11223344u);
    CHECK_EQ(pong->protocolVersion, std::uint16_t{2});
    CHECK_EQ(pong->gamePort, 28000);
    CHECK_EQ(pong->levelIndex, 13);
    CHECK_EQ(pong->playerCount, 8);
    CHECK_EQ(pong->maxPlayers, 8);
    CHECK_EQ(pong->serverName, std::string("Host Server"));
    CHECK_EQ(pong->levelName, std::string("Arc Hammer"));
    CHECK(pong->inMatch);

    const auto lobbyPong = roundTrip(DiscoveryPong{7, 2, 27015, 0, 1, 8, "Lobby Host", "Secret Base", false});
    REQUIRE(lobbyPong.has_value());
    CHECK_FALSE(lobbyPong->inMatch);

    const auto request = roundTrip(JoinRequest{0xA1B2C3D4, ident("Alice", 2, {10, 20, 30})});
    REQUIRE(request.has_value());
    CHECK_EQ(request->nonce, 0xA1B2C3D4u);
    expectIdentity(request->identity, ident("Alice", 2, {10, 20, 30}));

    const auto accept = roundTrip(JoinAccept{0x55667788, 7});
    REQUIRE(accept.has_value());
    CHECK_EQ(accept->nonce, 0x55667788u);
    CHECK_EQ(accept->playerId, 7);

    const auto reject = roundTrip(JoinReject{0x99AABBCC, "Lobby is full"});
    REQUIRE(reject.has_value());
    CHECK_EQ(reject->nonce, 0x99AABBCCu);
    CHECK_EQ(reject->reason, std::string("Lobby is full"));
}

TEST("session control messages round-trip field by field") {
    const auto disconnect = roundTrip(Disconnect{"goodbye"});
    REQUIRE(disconnect.has_value());
    CHECK_EQ(disconnect->reason, std::string("goodbye"));

    const auto kick = roundTrip(Kick{"Removed by host"});
    REQUIRE(kick.has_value());
    CHECK_EQ(kick->reason, std::string("Removed by host"));

    const auto ping = roundTrip(Ping{0xCAFEBABE});
    REQUIRE(ping.has_value());
    CHECK_EQ(ping->nonce, 0xCAFEBABEu);

    const auto pong = roundTrip(Pong{0x12345678});
    REQUIRE(pong.has_value());
    CHECK_EQ(pong->nonce, 0x12345678u);

    const auto ready = roundTrip(ReadyState{true});
    REQUIRE(ready.has_value());
    CHECK(ready->ready);

    const auto notReady = roundTrip(ReadyState{false});
    REQUIRE(notReady.has_value());
    CHECK_FALSE(notReady->ready);
}

TEST("protocol v2 lobby and match control messages round-trip field by field") {
    const auto readyOn = roundTrip(SetLobbyReady{true});
    REQUIRE(readyOn.has_value());
    CHECK(readyOn->ready);
    const auto readyOff = roundTrip(SetLobbyReady{false});
    REQUIRE(readyOff.has_value());
    CHECK_FALSE(readyOff->ready);

    const auto profile = roundTrip(UpdateProfile{ident("Bossk", 3, {12, 34, 56})});
    REQUIRE(profile.has_value());
    expectIdentity(profile->identity, ident("Bossk", 3, {12, 34, 56}));

    const auto config = roundTrip(UpdateLobbyConfig{Rules{8, true, false, true, false, 12}, 11, 2});
    REQUIRE(config.has_value());
    CHECK_EQ(config->rules, (Rules{8, true, false, true, false, 12}));
    CHECK_EQ(config->levelIndex, 11);
    CHECK_EQ(config->difficulty, 2);

    const auto start = roundTrip(StartMatch{true});
    REQUIRE(start.has_value());
    CHECK(start->force);
    const auto startSoft = roundTrip(StartMatch{false});
    REQUIRE(startSoft.has_value());
    CHECK_FALSE(startSoft->force);

    REQUIRE(roundTrip(ReturnToLobby{}).has_value());
    REQUIRE(roundTrip(JoinMatch{}).has_value());

    // The match flag travels both ways and the per-slot lobby flag survives.
    for (const bool inMatch : {false, true}) {
        const auto lobby = roundTrip(lobbyWith(inMatch, !inMatch));
        REQUIRE(lobby.has_value());
        CHECK_EQ(lobby->inMatch, inMatch);
        CHECK_EQ(lobby->slots[kHostId].lobbyReady, !inMatch);
    }
}

TEST("protocol v2 fields are validated individually") {
    const auto readyOn = encoded(SetLobbyReady{true});
    const auto readyOff = encoded(SetLobbyReady{false});
    const auto readyFlag = firstDifference(readyOn, readyOff);
    EXPECT_REJECT_AT(readyOn, readyFlag, 2);
    EXPECT_ACCEPT_AT(readyOn, readyFlag, 1);

    const auto startOn = encoded(StartMatch{true});
    const auto startOff = encoded(StartMatch{false});
    const auto startFlag = firstDifference(startOn, startOff);
    EXPECT_REJECT_AT(startOn, startFlag, 2);
    EXPECT_ACCEPT_AT(startOn, startFlag, 0);

    const auto pongIn = encoded(DiscoveryPong{1, 2, 28000, 3, 2, 8, "Host", "Level", true});
    const auto pongOut = encoded(DiscoveryPong{1, 2, 28000, 3, 2, 8, "Host", "Level", false});
    const auto pongFlag = firstDifference(pongIn, pongOut);
    EXPECT_REJECT_AT(pongIn, pongFlag, 2);
    EXPECT_ACCEPT_AT(pongIn, pongFlag, 0);

    const auto lobbyIn = encoded(lobbyWith(true, true));
    const auto lobbyOut = encoded(lobbyWith(false, true));
    const auto matchFlag = firstDifference(lobbyIn, lobbyOut);
    EXPECT_REJECT_AT(lobbyIn, matchFlag, 2);
    EXPECT_ACCEPT_AT(lobbyIn, matchFlag, 0);

    const auto lobbyReadyIn = encoded(lobbyWith(true, true));
    const auto lobbyReadyOut = encoded(lobbyWith(true, false));
    const auto lobbyReadyFlag = firstDifference(lobbyReadyIn, lobbyReadyOut);
    EXPECT_REJECT_AT(lobbyReadyIn, lobbyReadyFlag, 2);
    EXPECT_ACCEPT_AT(lobbyReadyIn, lobbyReadyFlag, 1);

    const auto profile = encoded(UpdateProfile{ident("Alice", 3, {9, 8, 7})});
    REQUIRE(profile.size() > 15);
    auto emptyName = profile;
    emptyName[11] = 0; // name length byte
    CHECK_FALSE(decode(emptyName).has_value());
    EXPECT_REJECT_AT(profile, 11, kMaxName + 1);
    auto emptyIdentity = UpdateProfile{};
    emptyIdentity.identity.name = "";
    CHECK(encode({0, emptyIdentity}).empty());
    auto badSprite = UpdateProfile{ident("Alice", 3, {9, 8, 7})};
    badSprite.identity.sprite = static_cast<std::uint8_t>(kSprites.size());
    CHECK(encode({0, badSprite}).empty());
    const auto spriteOffset = firstDifference(
        encoded(UpdateProfile{ident("Alice", 3, {9, 8, 7})}),
        encoded(UpdateProfile{ident("Alice", 2, {9, 8, 7})}));
    EXPECT_REJECT_AT(profile, spriteOffset, kSprites.size());
    EXPECT_ACCEPT_AT(profile, spriteOffset, kSprites.size() - 1);

    const auto config = encoded(UpdateLobbyConfig{Rules{8, true, false, true, false, 12}, 11, 2});
    REQUIRE_EQ(config.size(), std::size_t{23});
    EXPECT_REJECT_AT(config, 11, 1);  // maxPlayers below 2
    EXPECT_REJECT_AT(config, 11, 9);  // maxPlayers above 8
    EXPECT_REJECT_AT(config, 12, 2);  // friendlyFire is a bool byte
    EXPECT_REJECT_AT(config, 13, 2);  // doomRespawn
    EXPECT_REJECT_AT(config, 14, 2);  // weaponStay
    EXPECT_REJECT_AT(config, 15, 2);  // sharedKeys
    EXPECT_REJECT_AT(config, 16, 61); // respawnDelaySec
    EXPECT_REJECT_AT(config, 17, 2);  // cutscenes
    EXPECT_ACCEPT_AT(config, 18, kAvengerLevelIndex); // El Vengador (Vault bonus level)
    EXPECT_REJECT_AT(config, 18, kLevelNames.size()); // level index past the table
    EXPECT_REJECT_AT(config, 19, 3);  // difficulty
    EXPECT_ACCEPT_AT(config, 19, 2);
    CHECK(encode({0, UpdateLobbyConfig{Rules{8, true, false, true, false, 12}, static_cast<std::uint8_t>(kLevelNames.size()), 0}}).empty());
    CHECK(encode({0, UpdateLobbyConfig{Rules{8, true, false, true, false, 12}, 0, 3}}).empty());
}

TEST("structured fuzz over protocol v2 messages stays canonical and crash free") {
    const std::array<std::pair<const char*, Message>, 8> targets{{
        {"DiscoveryPong", DiscoveryPong{1, 2, 28000, 3, 2, 8, "Host", "Level", true}},
        {"LobbyState", fullLobby()},
        {"SetLobbyReady", SetLobbyReady{true}},
        {"UpdateProfile", UpdateProfile{ident("Fuzz", 1, {1, 2, 3})}},
        {"UpdateLobbyConfig", UpdateLobbyConfig{Rules{8, true, false, true, false, 12}, 3, 1}},
        {"StartMatch", StartMatch{true}},
        {"ReturnToLobby", ReturnToLobby{}},
        {"JoinMatch", JoinMatch{}},
    }};
    const std::array<std::uint8_t, 6> hostile{0x00, 0x01, 0x02, 0x7f, 0x80, 0xff};
    for (const auto& [name, message] : targets) {
        const auto original = encode({0x01020304u, message});
        REQUIRE(!original.empty());
        for (std::size_t position = 0; position < original.size(); ++position) {
            for (const auto value : hostile) {
                auto bytes = original;
                bytes[position] = value;
                ++dftest::state().checks;
                std::optional<Packet> decoded;
                try {
                    decoded = decode(bytes);
                } catch (...) {
                    dftest::reportFailure(__FILE__, __LINE__,
                        std::string("decode threw for fuzzed ") + name);
                    continue;
                }
                if (!decoded) continue;
                if (encode(*decoded) != bytes) {
                    dftest::reportFailure(__FILE__, __LINE__,
                        std::string("fuzzed ") + name + " re-encoded differently");
                }
            }
        }
    }
}

TEST("lobby state with all eight slots round-trips") {
    const auto lobby = roundTrip(fullLobby());
    REQUIRE(lobby.has_value());
    CHECK_EQ(lobby->rules, (Rules{8, true, false, true, false, 17}));
    CHECK(lobby->inMatch);
    CHECK_EQ(lobby->levelIndex, 13);
    CHECK_EQ(lobby->difficulty, 2);
    for (std::size_t i = 0; i < kMaxPlayers; ++i) {
        CHECK_EQ(lobby->slots[i].occupied, true);
        CHECK_EQ(lobby->slots[i].ready, (i % 2) != 0);
        CHECK_EQ(lobby->slots[i].alive, true);
        CHECK_EQ(lobby->slots[i].lobbyReady, (i % 3) != 0);
        CHECK_EQ(lobby->slots[i].incarnation, static_cast<std::uint32_t>(100 + i));
        CHECK_EQ(lobby->slots[i].health, static_cast<std::uint16_t>(100 + i));
        CHECK_EQ(lobby->slots[i].shields, static_cast<std::uint16_t>(i * 10));
        CHECK_EQ(lobby->slots[i].pingMs, static_cast<std::uint16_t>(i * 5));
        expectIdentity(lobby->slots[i].identity, slot(static_cast<std::uint8_t>(i)).identity);
    }
    // Unoccupied slots cost a single byte, which keeps 8-slot lobbies small.
    LobbyState empty;
    empty.rules = {};
    const auto emptyBytes = encoded(empty);
    CHECK_LT(emptyBytes.size(), std::size_t{64});
    const auto emptyDecoded = decode(emptyBytes);
    REQUIRE(emptyDecoded.has_value());
    const auto* emptyLobby = std::get_if<LobbyState>(&emptyDecoded->message);
    REQUIRE(emptyLobby != nullptr);
    CHECK_EQ(emptyLobby->rules.maxPlayers, 8);
    CHECK_FALSE(emptyLobby->inMatch);
}

TEST("level and player state round-trip field by field") {
    const auto level = roundTrip(LevelChange{13, 2, 0xAABBCCDDu, "Arc Hammer"});
    REQUIRE(level.has_value());
    CHECK_EQ(level->levelIndex, 13);
    CHECK_EQ(level->difficulty, 2);
    CHECK_EQ(level->sessionGeneration, 0xAABBCCDDu);
    CHECK_EQ(level->levelName, std::string("Arc Hammer"));

    const auto expected = playerState();
    const auto state = roundTrip(expected);
    REQUIRE(state.has_value());
    CHECK_EQ(state->playerId, expected.playerId);
    CHECK_EQ(state->flags, expected.flags);
    CHECK_EQ(state->weaponId, expected.weaponId);
    CHECK_EQ(state->animState, expected.animState);
    CHECK_EQ(state->seq, expected.seq);
    CHECK_EQ(state->timestampMs, expected.timestampMs);
    CHECK_EQ(state->incarnation, expected.incarnation);
    expectVec(state->pos, expected.pos);
    expectVec(state->vel, expected.vel);
    CHECK_EQ(state->yaw, expected.yaw);
    CHECK_EQ(state->pitch, expected.pitch);
    CHECK_EQ(state->sectorId, expected.sectorId);
    CHECK_EQ(state->health, expected.health);
    CHECK_EQ(state->shields, expected.shields);
    CHECK_EQ(state->yaw, 16383); // last legal 14-bit angle
}

TEST("world event messages round-trip field by field") {
    const auto inf = roundTrip(WorldInfEvent{3, 2, 10, 20, 30, 7, 5});
    REQUIRE(inf.has_value());
    CHECK_EQ(inf->senderId, 3);
    CHECK_EQ(inf->eventType, 2);
    CHECK_EQ(inf->sectorId, 10);
    CHECK_EQ(inf->wallId, 20);
    CHECK_EQ(inf->targetId, 30);
    CHECK_EQ(inf->msgType, 7);
    CHECK_EQ(inf->param, 5);

    const auto elevators = roundTrip(elevatorSync(kMaxElevators));
    REQUIRE(elevators.has_value());
    REQUIRE_EQ(elevators->elevators.size(), kMaxElevators);
    for (std::size_t i = 0; i < kMaxElevators; ++i) {
        CHECK_EQ(elevators->elevators[i].id, static_cast<std::int32_t>(i));
        CHECK_EQ(elevators->elevators[i].height,
                 static_cast<Fixed>(static_cast<std::int32_t>(i) * 0x10000 - 0x200000));
        CHECK_EQ(elevators->elevators[i].state, static_cast<std::uint8_t>(i % 4));
    }

    for (const auto kind : {ItemKind::Key, ItemKind::Goal, ItemKind::Item, ItemKind::Weapon}) {
        const auto item = roundTrip(ItemKeyGoalEvent{5, kind, 0x17, 3, 9});
        REQUIRE(item.has_value());
        CHECK_EQ(item->senderId, 5);
        CHECK(item->kind == kind);
        CHECK_EQ(item->id, 0x17);
        CHECK_EQ(item->sectorId, 3);
        CHECK_EQ(item->objIndex, 9);
    }
}

TEST("enemy, projectile and explosion messages round-trip field by field") {
    const auto snapshot = roundTrip(enemySnapshot(kMaxEnemies));
    REQUIRE(snapshot.has_value());
    CHECK_EQ(snapshot->seq, 4242u);
    CHECK_EQ(snapshot->timestampMs, 987654u);
    REQUIRE_EQ(snapshot->enemies.size(), kMaxEnemies);
    const auto reference = enemySnapshot(kMaxEnemies);
    for (std::size_t i = 0; i < kMaxEnemies; ++i) {
        const auto& actual = snapshot->enemies[i];
        const auto& expected = reference.enemies[i];
        CHECK_EQ(actual.enemyNetId, expected.enemyNetId);
        expectVec(actual.pos, expected.pos);
        CHECK_EQ(actual.yaw, expected.yaw);
        CHECK_EQ(actual.sectorId, expected.sectorId);
        CHECK_EQ(actual.animState, expected.animState);
        CHECK_EQ(actual.frame, expected.frame);
        CHECK_EQ(actual.hp, expected.hp);
        CHECK_EQ(actual.flags, expected.flags);
    }
    CHECK_LT(encode({7, EnemySnapshot{1, 2, snapshot->enemies}}).size(), kMaxPacket);

    const auto damage = roundTrip(EnemyDamageEvent{2, 5, 99, 13, {fixed(1), fixed(2), fixed(3)}, true});
    REQUIRE(damage.has_value());
    CHECK_EQ(damage->attackerId, 2);
    CHECK_EQ(damage->weaponId, 5);
    CHECK_EQ(damage->enemyNetId, 99u);
    CHECK_EQ(damage->damage, 13);
    expectVec(damage->hit, {fixed(1), fixed(2), fixed(3)});
    CHECK(damage->killed);

    const auto projectile = roundTrip(ProjectileSpawnEvent{
        4, 2, {fixed(1), fixed(2), fixed(3)}, {fixed(-1), 0, fixed(1)}, fixed(9), 21});
    REQUIRE(projectile.has_value());
    CHECK_EQ(projectile->ownerId, 4);
    CHECK_EQ(projectile->projType, 2);
    expectVec(projectile->pos, {fixed(1), fixed(2), fixed(3)});
    expectVec(projectile->dir, {fixed(-1), 0, fixed(1)});
    CHECK_EQ(projectile->speed, static_cast<Fixed>(fixed(9)));
    CHECK_EQ(projectile->damage, 21);

    const auto explosion = roundTrip(ExplosionEvent{1, 3, {fixed(4), fixed(5), fixed(6)}, 12});
    REQUIRE(explosion.has_value());
    CHECK_EQ(explosion->ownerId, 1);
    CHECK_EQ(explosion->expType, 3);
    expectVec(explosion->pos, {fixed(4), fixed(5), fixed(6)});
    CHECK_EQ(explosion->sectorId, 12);
}

TEST("combat and chat messages round-trip field by field") {
    const auto combat = roundTrip(PlayerCombatEvent{1, kNoPlayer, 50, true, {fixed(7), fixed(8), fixed(9)}, 8});
    REQUIRE(combat.has_value());
    CHECK_EQ(combat->victimId, 1);
    CHECK_EQ(combat->attackerId, kNoPlayer);
    CHECK_EQ(combat->damage, 50);
    CHECK(combat->died);
    expectVec(combat->respawn, {fixed(7), fixed(8), fixed(9)});
    CHECK_EQ(combat->respawnSector, 8);

    const auto chat = roundTrip(ChatMessage{6, "hello coop"});
    REQUIRE(chat.has_value());
    CHECK_EQ(chat->senderId, 6);
    CHECK_EQ(chat->text, std::string("hello coop"));

    const auto maximal = std::string(kMaxChat, 'x');
    const auto longChat = roundTrip(ChatMessage{0, maximal});
    REQUIRE(longChat.has_value());
    CHECK_EQ(longChat->text.size(), kMaxChat);
}

TEST("encoding rejects oversized strings, arrays and out-of-range fields") {
    CHECK(encode({0, JoinRequest{1, ident(std::string(kMaxName + 1, 'n'))}}).empty());
    CHECK(encode({0, ChatMessage{0, std::string(kMaxChat + 1, 'c')}}).empty());
    CHECK(encode({0, ChatMessage{0, ""}}).empty());
    CHECK(encode({0, EnemySnapshot{1, 2, enemySnapshot(kMaxEnemies + 1).enemies}}).empty());
    CHECK(encode({0, ElevatorSync{elevatorSync(kMaxElevators + 1).elevators}}).empty());
    CHECK(encode({0, DiscoveryPong{1, 2, 27015, 13, 1, 8, "Host", std::string(49, 'L'), false}}).empty());
    CHECK(encode({0, DiscoveryPong{1, 2, 0, 0, 1, 8, "Host", "Level", false}}).empty()); // zero port
    CHECK(encode({0, JoinAccept{1, kHostId}}).empty());
    CHECK(encode({0, JoinAccept{1, static_cast<std::uint8_t>(kMaxPlayers)}}).empty());
    CHECK(encode({0, LevelChange{0, 1, 0, "Secret Base"}}).empty()); // generation must be non-zero
    CHECK(encode({0, LevelChange{static_cast<std::uint8_t>(kLevelNames.size()), 1, 1, "Too Far"}}).empty());
    CHECK(encode({0, LevelChange{0, 3, 1, "Secret Base"}}).empty());
    auto badLobby = fullLobby();
    badLobby.rules.maxPlayers = 1;
    CHECK(encode({0, badLobby}).empty());
    badLobby = fullLobby();
    badLobby.rules.maxPlayers = 9;
    CHECK(encode({0, badLobby}).empty());
    badLobby = fullLobby();
    badLobby.rules.respawnDelaySec = 61;
    CHECK(encode({0, badLobby}).empty());

    auto badPlayer = playerState();
    badPlayer.playerId = kMaxPlayers;
    CHECK(encode({0, badPlayer}).empty());
    badPlayer.playerId = kNoPlayer;
    CHECK(encode({0, badPlayer}).empty());
    badPlayer = playerState();
    badPlayer.yaw = 16384;
    CHECK(encode({0, badPlayer}).empty());
    badPlayer = playerState();
    badPlayer.pitch = 16384;
    CHECK(encode({0, badPlayer}).empty());

    auto badEnemy = enemySnapshot(1);
    badEnemy.enemies.front().yaw = 16384;
    CHECK(encode({0, badEnemy}).empty());

    auto badItem = ItemKeyGoalEvent{0, ItemKind::Weapon, 0, 0, 0};
    badItem.kind = static_cast<ItemKind>(4);
    CHECK(encode({0, badItem}).empty());

    CHECK(encode({0, ChatMessage{0, std::string("control\nchar")}}).empty());
    CHECK(encode({0, ChatMessage{0, std::string("\xed\xa0\x80")}}).empty()); // UTF-8 surrogate
}

TEST("every truncated prefix of every message is rejected") {
    for (const auto& [name, packet] : samples()) {
        const auto bytes = encode(packet);
        REQUIRE(!bytes.empty());
        for (std::size_t length = 0; length < bytes.size(); ++length) {
            ++dftest::state().checks;
            bool accepted = false;
            try {
                accepted = decode(std::span<const std::uint8_t>(bytes.data(), length)).has_value();
            } catch (...) {
                accepted = true; // an exception is a failure too
            }
            if (accepted) {
                dftest::reportFailure(__FILE__, __LINE__,
                    std::string("truncated ") + name + " (" + std::to_string(length) + "/" +
                        std::to_string(bytes.size()) + ") decoded");
                break;
            }
        }
    }
}

TEST("corrupted headers, kinds and trailing bytes are rejected") {
    const auto bytes = encoded(playerState());
    REQUIRE(bytes.size() > 12);
    auto copy = bytes;
    copy[0] ^= 0xFF; // magic
    CHECK_FALSE(decode(copy).has_value());
    copy = bytes;
    copy[4] ^= 0x01; // protocol version
    CHECK_FALSE(decode(copy).has_value());
    copy = bytes;
    copy[4] = 1; // protocol v1 is no longer accepted
    copy[5] = 0;
    CHECK_FALSE(decode(copy).has_value());
    copy = bytes;
    copy[6] = 28; // one past the last variant
    CHECK_FALSE(decode(copy).has_value());
    copy = bytes;
    copy[6] = 255;
    CHECK_FALSE(decode(copy).has_value());
    copy = bytes;
    copy.push_back(0); // trailing garbage
    CHECK_FALSE(decode(copy).has_value());
    copy = bytes;
    copy.push_back(0);
    copy.push_back(0);
    CHECK_FALSE(decode(copy).has_value());

    const std::vector<std::uint8_t> oversized(kMaxPacket + 1, 0);
    CHECK_FALSE(decode(oversized).has_value());
    const std::vector<std::uint8_t> atLimit(kMaxPacket, 0);
    CHECK_FALSE(decode(atLimit).has_value());
}

TEST("decoder rejects out-of-range player ids, enums, bools and limits") {
    const auto player = encoded(playerState(7));
    REQUIRE(player.size() > 62);
    EXPECT_REJECT_AT(player, 11, 8);    // playerId
    EXPECT_REJECT_AT(player, 11, 255);  // kNoPlayer is not allowed for PlayerState
    EXPECT_ACCEPT_AT(player, 11, 0);    // host id is legal
    auto highYaw = player;
    highYaw[48] = 0x00;
    highYaw[49] = 0x40; // 16384, one past the 14-bit angle range
    CHECK_FALSE(decode(highYaw).has_value());

    const auto accept = encoded(JoinAccept{1, 7});
    REQUIRE(accept.size() > 15);
    EXPECT_REJECT_AT(accept, 15, kHostId);
    EXPECT_REJECT_AT(accept, 15, kMaxPlayers);
    EXPECT_ACCEPT_AT(accept, 15, 7);

    const auto level = encoded(LevelChange{13, 2, 1, "Arc Hammer"});
    REQUIRE(level.size() > 18);
    EXPECT_REJECT_AT(level, 11, kLevelNames.size()); // level index past the table
    EXPECT_REJECT_AT(level, 12, 3);  // difficulty
    auto zeroGeneration = level;
    zeroGeneration[13] = 0;
    zeroGeneration[14] = 0;
    zeroGeneration[15] = 0;
    zeroGeneration[16] = 0;
    CHECK_FALSE(decode(zeroGeneration).has_value());

    const auto enemy = encoded(enemySnapshot(2));
    REQUIRE(enemy.size() > 21);
    EXPECT_REJECT_AT(enemy, 19, kMaxEnemies + 1); // enemy count limit
    EXPECT_ACCEPT_AT(enemy, 19, 2);               // unchanged count still decodes

    const auto elevators = encoded(elevatorSync(2));
    REQUIRE(elevators.size() > 11);
    EXPECT_REJECT_AT(elevators, 11, kMaxElevators + 1);

    const auto ready = encoded(ReadyState{true});
    REQUIRE(ready.size() > 11);
    EXPECT_REJECT_AT(ready, 11, 2); // bool must be 0 or 1
    EXPECT_ACCEPT_AT(ready, 11, 0);

    const auto item = encoded(ItemKeyGoalEvent{1, ItemKind::Weapon, 0, 0, 0});
    REQUIRE(item.size() > 12);
    EXPECT_REJECT_AT(item, 11, 8); // sender id
    EXPECT_REJECT_AT(item, 12, 4); // ItemKind past Weapon

    const auto inf = encoded(WorldInfEvent{1, 2, 3, 4, 5, 6, 7});
    REQUIRE(inf.size() > 11);
    EXPECT_REJECT_AT(inf, 11, 8);

    const auto damage = encoded(EnemyDamageEvent{1, 2, 3, 4, {0, 0, 0}, false});
    REQUIRE(damage.size() > 11);
    EXPECT_REJECT_AT(damage, 11, 8);

    const auto projectile = encoded(ProjectileSpawnEvent{1, 2, {0, 0, 0}, {0, 0, 0}, 3, 4});
    REQUIRE(projectile.size() > 11);
    EXPECT_REJECT_AT(projectile, 11, 8);

    const auto explosion = encoded(ExplosionEvent{1, 2, {0, 0, 0}, 3});
    REQUIRE(explosion.size() > 11);
    EXPECT_REJECT_AT(explosion, 11, 8);

    const auto combat = encoded(PlayerCombatEvent{1, 2, 3, true, {0, 0, 0}, 4});
    REQUIRE(combat.size() > 12);
    EXPECT_REJECT_AT(combat, 11, 8);  // victim id
    EXPECT_REJECT_AT(combat, 12, 8);  // attacker id (kNoPlayer only)
    EXPECT_ACCEPT_AT(combat, 12, kNoPlayer);

    const auto chat = encoded(ChatMessage{1, "hi"});
    REQUIRE(chat.size() > 14);
    EXPECT_REJECT_AT(chat, 11, 8);    // sender id
    EXPECT_REJECT_AT(chat, 12, 200);  // length beyond kMaxChat
    auto emptyChat = chat;
    emptyChat[12] = 0;
    CHECK_FALSE(decode(emptyChat).has_value());
    EXPECT_REJECT_AT(chat, 13, 0x0A);  // control character is not valid UTF-8 text

    const auto request = encoded(JoinRequest{1, ident("Alice", 2, {1, 2, 3})});
    REQUIRE(request.size() > 16);
    auto emptyName = request;
    emptyName[15] = 0;
    CHECK_FALSE(decode(emptyName).has_value());
    EXPECT_REJECT_AT(request, 15, 40); // name longer than the packet holds

    const auto pong = encoded(DiscoveryPong{1, 2, 28000, 3, 2, 8, "Host", "Level", false});
    REQUIRE(pong.size() > 21);
    auto zeroPort = pong;
    zeroPort[17] = 0;
    zeroPort[18] = 0;
    CHECK_FALSE(decode(zeroPort).has_value());
    EXPECT_REJECT_AT(pong, 19, kLevelNames.size()); // level index
    EXPECT_REJECT_AT(pong, 21, 9);  // max players
    EXPECT_REJECT_AT(pong, 20, 9);  // player count above max players
}

TEST("lobby rules bytes are validated individually") {
    const auto lobby = encoded(fullLobby());
    REQUIRE(lobby.size() > 17);
    EXPECT_REJECT_AT(lobby, 11, 1);  // maxPlayers below 2
    EXPECT_REJECT_AT(lobby, 11, 9);  // maxPlayers above 8
    EXPECT_REJECT_AT(lobby, 12, 2);  // friendlyFire is a bool byte
    EXPECT_REJECT_AT(lobby, 13, 2);  // doomRespawn
    EXPECT_REJECT_AT(lobby, 14, 2);  // weaponStay
    EXPECT_REJECT_AT(lobby, 15, 2);  // sharedKeys
    EXPECT_REJECT_AT(lobby, 16, 61); // respawnDelaySec above 60
    EXPECT_ACCEPT_AT(lobby, 16, 60);
}

TEST("validUtf8 accepts legal text and rejects malformed sequences") {
    CHECK(validUtf8(""));
    CHECK(validUtf8("hello coop"));
    CHECK(validUtf8("caf\xc3\xa9"));
    CHECK(validUtf8("\xe6\x97\xa5\xe6\x9c\xac\xe8\xaa\x9e"));
    CHECK(validUtf8("\xf0\x9f\x98\x80"));
    CHECK(validUtf8("line with ~ punctuation!"));
    CHECK_FALSE(validUtf8("\xc0\x80"));           // overlong two-byte form
    CHECK_FALSE(validUtf8("\xe0\x80\x80"));       // overlong three-byte form
    CHECK_FALSE(validUtf8("\xed\xa0\x80"));       // UTF-16 surrogate
    CHECK_FALSE(validUtf8("\xf4\x90\x80\x80"));   // above U+10FFFF
    CHECK_FALSE(validUtf8("\x80"));               // lone continuation byte
    CHECK_FALSE(validUtf8("\xc3"));               // truncated sequence
    CHECK_FALSE(validUtf8("\x1b"));               // control character
    CHECK_FALSE(validUtf8("\x7f"));               // delete
    CHECK_FALSE(validUtf8("\xff"));               // invalid lead byte
    CHECK_FALSE(validUtf8(std::string_view("a\nb", 3)));
}

TEST("reliable classification matches the transport contract") {
    for (const auto& [name, packet] : samples()) {
        const bool expected = !std::holds_alternative<DiscoveryPing>(packet.message) &&
            !std::holds_alternative<DiscoveryPong>(packet.message) &&
            !std::holds_alternative<Ping>(packet.message) && !std::holds_alternative<Pong>(packet.message) &&
            !std::holds_alternative<PlayerState>(packet.message) &&
            !std::holds_alternative<EnemySnapshot>(packet.message) &&
            !std::holds_alternative<ElevatorSync>(packet.message);
        CHECK_MSG(reliable(packet.message) == expected, name);
    }
    CHECK_FALSE(reliable(DiscoveryPing{}));
    CHECK_FALSE(reliable(DiscoveryPong{}));
    CHECK_FALSE(reliable(Ping{}));
    CHECK_FALSE(reliable(Pong{}));
    CHECK_FALSE(reliable(PlayerState{}));
    CHECK_FALSE(reliable(EnemySnapshot{}));
    CHECK_FALSE(reliable(ElevatorSync{}));
    CHECK(reliable(JoinRequest{}));
    CHECK(reliable(JoinAccept{}));
    CHECK(reliable(JoinReject{}));
    CHECK(reliable(Disconnect{}));
    CHECK(reliable(Kick{}));
    CHECK(reliable(LobbyState{}));
    CHECK(reliable(LevelChange{}));
    CHECK(reliable(WorldInfEvent{}));
    CHECK(reliable(ItemKeyGoalEvent{}));
    CHECK(reliable(EnemyDamageEvent{}));
    CHECK(reliable(ProjectileSpawnEvent{}));
    CHECK(reliable(ExplosionEvent{}));
    CHECK(reliable(PlayerCombatEvent{}));
    CHECK(reliable(ChatMessage{}));
    CHECK(reliable(ReadyState{}));
    CHECK(reliable(SetLobbyReady{}));
    CHECK(reliable(UpdateProfile{}));
    CHECK(reliable(UpdateLobbyConfig{}));
    CHECK(reliable(StartMatch{}));
    CHECK(reliable(ReturnToLobby{}));
    CHECK(reliable(JoinMatch{}));
}

TEST("sequence comparison uses wraparound arithmetic") {
    CHECK(newer(2, 1));
    CHECK_FALSE(newer(1, 2));
    CHECK_FALSE(newer(5, 5));
    CHECK(newer(0, 0xffffffffu));
    CHECK_FALSE(newer(0xffffffffu, 0));
    CHECK(newer(0x7fffffffu, 0x00000000u));
    CHECK_FALSE(newer(0x80000000u, 0x00000000u));
    CHECK_FALSE(newer(0x80000001u, 0x00000001u));
}

TEST("random garbage never crashes, throws or decodes inconsistently") {
    std::mt19937 random(0xD3C0FFEEu);
    std::uniform_int_distribution<int> lengthDistribution(0, 1900);
    std::uniform_int_distribution<int> byteDistribution(0, 255);
    for (int iteration = 0; iteration < 600; ++iteration) {
        std::vector<std::uint8_t> bytes(static_cast<std::size_t>(lengthDistribution(random)));
        for (auto& byte : bytes) byte = static_cast<std::uint8_t>(byteDistribution(random));
        ++dftest::state().checks;
        std::optional<Packet> decoded;
        bool threw = false;
        try {
            decoded = decode(bytes);
        } catch (...) {
            threw = true;
        }
        if (threw) {
            dftest::reportFailure(__FILE__, __LINE__, "decode threw on random bytes");
            break;
        }
        if (decoded) {
            const auto again = encode(*decoded);
            ++dftest::state().checks;
            if (again != bytes) {
                dftest::reportFailure(__FILE__, __LINE__, "random packet re-encoded differently");
                break;
            }
        }
    }
}

TEST("mutated valid packets never crash and stay canonical") {
    std::mt19937 random(0x5EED1234u);
    std::uniform_int_distribution<int> byteDistribution(0, 255);
    for (const auto& [name, packet] : samples()) {
        const auto original = encode(packet);
        REQUIRE(!original.empty());
        for (int mutation = 0; mutation < 40; ++mutation) {
            auto bytes = original;
            const auto position = static_cast<std::size_t>(random() % bytes.size());
            bytes[position] = static_cast<std::uint8_t>(byteDistribution(random));
            ++dftest::state().checks;
            std::optional<Packet> decoded;
            try {
                decoded = decode(bytes);
            } catch (...) {
                dftest::reportFailure(__FILE__, __LINE__,
                    std::string("decode threw for mutated ") + name);
                break;
            }
            if (decoded) {
                ++dftest::state().checks;
                if (encode(*decoded) != bytes) {
                    dftest::reportFailure(__FILE__, __LINE__,
                        std::string("mutated ") + name + " re-encoded differently");
                    break;
                }
            }
        }
    }
}

TEST("maximum payloads stay inside the 1536 byte datagram budget") {
    const auto lobbyBytes = encode({1, fullLobby()});
    CHECK_LT(lobbyBytes.size(), kMaxPacket);
    const auto enemyBytes = encode({1, enemySnapshot(kMaxEnemies)});
    CHECK_LT(enemyBytes.size(), kMaxPacket);
    const auto elevatorBytes = encode({1, elevatorSync(kMaxElevators)});
    CHECK_LT(elevatorBytes.size(), kMaxPacket);
    const auto chatBytes = encode({1, ChatMessage{0, std::string(kMaxChat, 'c')}});
    CHECK_LT(chatBytes.size(), kMaxPacket);
    const auto pongBytes = encode({0, DiscoveryPong{1, 2, 27016, 13, 8, 8,
        std::string(kMaxName, 'S'), std::string(48, 'L'), true}});
    CHECK_LT(pongBytes.size(), kMaxPacket);
    const auto profileBytes = encode({1, UpdateProfile{ident(std::string(kMaxName, 'P'))}});
    CHECK_LT(profileBytes.size(), kMaxPacket);
    const auto configBytes = encode({1, UpdateLobbyConfig{Rules{}, 13, 2}});
    CHECK_LT(configBytes.size(), kMaxPacket);

    // The longest mission list with the longest map names still fits next to a full lobby.
    Playlist playlist;
    for (std::size_t i = 0; i < kMaxPlaylist; ++i) {
        MapRef map{std::string(kMaxMapName, 'M'), 1, {}, 0x3FFF};
        map.hash[0] = static_cast<std::uint8_t>(i % kMaxPlaylistMaps);
        CHECK(playlist.add({static_cast<std::uint8_t>(i % kCampaignLevelCount), map}));
    }
    CHECK_FALSE(playlist.add({0, {}}));
    auto lobby = fullLobby();
    lobby.map = playlist.maps[0];
    lobby.levelIndex = 0;
    lobby.playlist = playlist;
    const auto listBytes = encode({1, lobby});
    CHECK_FALSE(listBytes.empty());
    CHECK_LE(listBytes.size(), kMaxPacket);
}

TEST("a mission list round-trips and refuses missions its maps do not have") {
    MapRef map{"CAMP", 100, {}, 0b101};
    map.hash[0] = 1;
    UpdateLobbyConfig config{Rules{}, 0, 1};
    CHECK(config.playlist.add({0, map}));
    CHECK(config.playlist.add({4, {}}));
    CHECK(config.playlist.add({2, map}));
    CHECK_EQ(config.playlist.maps.size(), std::size_t{1});
    const auto decoded = decode(encode({0, config}));
    REQUIRE(decoded.has_value());
    const auto& list = std::get<UpdateLobbyConfig>(decoded->message).playlist;
    CHECK(list == config.playlist);
    CHECK(list.at(2).map == map);
    CHECK_FALSE(list.at(1).map.custom());

    auto bad = config;
    bad.playlist.entries[0].level = 1; // not one of the map's missions
    CHECK(encode({0, bad}).empty());
    bad = config;
    bad.playlist.entries[0].map = 3; // no such map
    CHECK(encode({0, bad}).empty());
}

TEST("the next mission follows the list, the custom campaign or the shipped campaign") {
    LobbyState lobby;
    lobby.levelIndex = 12;
    CHECK_EQ(nextMission(lobby)->level, 13);
    lobby.levelIndex = 13;
    CHECK_FALSE(nextMission(lobby).has_value());
    lobby.levelIndex = kAvengerLevelIndex;
    CHECK_FALSE(nextMission(lobby).has_value());

    lobby.map = {"CAMP", 100, {}, 0b1001};
    lobby.levelIndex = 0;
    CHECK_EQ(nextMission(lobby)->level, 3);
    CHECK(nextMission(lobby)->map == lobby.map);
    lobby.levelIndex = 3;
    CHECK_FALSE(nextMission(lobby).has_value());

    lobby.playlist.add({3, lobby.map});
    lobby.playlist.add({6, {}});
    CHECK_EQ(nextMission(lobby)->level, 6);
    lobby.playlistIndex = 1;
    CHECK_FALSE(nextMission(lobby).has_value());
}

DFTEST_MAIN
