#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

namespace df::net {
inline constexpr std::size_t kMaxPlayers = 8, kMaxEnemies = 48, kMaxElevators = 64;
inline constexpr std::size_t kMaxPacket = 1536, kMaxName = 32, kMaxChat = 160;
// The mod release (0.5.0 -> 500). Packets from any other release are ignored.
inline constexpr std::uint16_t kProtocolVersion = DF_VERSION_CODE;
inline constexpr std::uint16_t kGamePort = 27015, kDiscoveryPort = 27016;
inline constexpr std::uint8_t kHostId = 0, kNoPlayer = 255;

// Only actors with a gun and their own walking and firing frames.
inline constexpr std::array kSprites{
    "COMMANDO.WAX", "STORMFIN.WAX", "OFFCFIN.WAX", "BOSSK.WAX"
};
inline constexpr std::array kLevelNames{
    "Secret Base", "Talay: Tak Base", "Anoat City", "Research Facility",
    "Gromas Mines", "Detention Center", "Ramsees Hed", "Robotics Facility",
    "Nar Shaddaa", "Jabba's Ship", "Imperial City", "Fuel Station",
    "Executor", "Arc Hammer", "The Avenger"
};
inline constexpr std::uint8_t kCampaignLevelCount = 14;
inline constexpr std::uint8_t kAvengerLevelIndex = 14;

using Fixed = std::int32_t;
using Angle = std::uint16_t;
using Color = std::array<std::uint8_t, 3>;
using Sha256 = std::array<std::uint8_t, 32>;
inline constexpr std::size_t kMaxMapName = 40;
// The host's mission list: this many missions, from this many different custom maps.
inline constexpr std::size_t kMaxPlaylist = 32, kMaxPlaylistMaps = 8;
inline constexpr std::uint8_t kCampaignMap = 255;
// A custom mission (.gob). An empty name means the shipped campaign.
struct MapRef {
    std::string name; // file name without extension
    std::uint32_t size{};
    Sha256 hash{};
    std::uint16_t levels{1}; // bit n: the engine's mission n belongs to this map
    bool hoth{}; // shared-key override applies only to this mission
    [[nodiscard]] bool custom() const { return !name.empty(); }
    [[nodiscard]] bool has(std::uint8_t level) const {
        return level < kCampaignLevelCount && (levels >> level & 1) != 0;
    }
    bool operator==(const MapRef&) const = default;
};
struct Mission {
    std::uint8_t level{};
    MapRef map{};
    bool operator==(const Mission&) const = default;
};
struct PlaylistEntry {
    std::uint8_t level{}, map{kCampaignMap}; // index into Playlist::maps
    bool operator==(const PlaylistEntry&) const = default;
};
// Missions the host chose to play one after another. Each custom map is stored once.
struct Playlist {
    std::vector<MapRef> maps;
    std::vector<PlaylistEntry> entries;
    [[nodiscard]] bool empty() const { return entries.empty(); }
    [[nodiscard]] std::size_t size() const { return entries.size(); }
    [[nodiscard]] Mission at(std::size_t index) const;
    [[nodiscard]] std::vector<Mission> missions() const;
    // False, leaving the list as it was, when it has no room left.
    bool add(const Mission& mission);
    bool operator==(const Playlist&) const = default;
};
struct Vec3 {
    Fixed x{}, y{}, z{};
    bool operator==(const Vec3&) const = default;
};
enum PlayerFlags : std::uint8_t { Alive = 1, Firing = 2, InLevel = 4 };

struct Rules {
    std::uint8_t maxPlayers{8};
    bool friendlyFire{}, doomRespawn{true}, weaponStay{true}, sharedKeys{true};
    std::uint8_t respawnDelaySec{3};
    bool cutscenes{true}; // the shipped campaign's, skipped only when every viewer asks
    bool operator==(const Rules&) const = default;
};
// Names a character the player installed themselves (the first bytes of the WAX file's SHA-256).
// Zero means one of the game's own characters. The mod never ships or transfers these files:
// a player without the very same file simply sees the stock character in `sprite` instead.
using CharacterId = std::uint64_t;
struct Identity {
    std::string name{"Player"};
    std::uint8_t sprite{}; // the stock character, also the stand-in for `character`
    Color color{79, 212, 226};
    CharacterId character{};
};
struct DiscoveryPing { std::uint32_t nonce{}; };
struct DiscoveryPong {
    std::uint32_t nonce{};
    std::uint16_t protocolVersion{kProtocolVersion}, gamePort{kGamePort};
    std::uint8_t levelIndex{}, playerCount{}, maxPlayers{8};
    std::string serverName, levelName;
    bool inMatch{};
};
struct JoinRequest { std::uint32_t nonce{}; Identity identity; };
struct JoinAccept { std::uint32_t nonce{}; std::uint8_t playerId{}; };
struct JoinReject { std::uint32_t nonce{}; std::string reason; };
struct Disconnect { std::string reason; };
struct Kick { std::string reason; };
struct Ping { std::uint32_t nonce{}; };
struct Pong { std::uint32_t nonce{}; };
struct Slot {
    bool occupied{}, ready{}, alive{};
    Identity identity;
    std::uint32_t incarnation{};
    std::uint16_t health{100}, shields{}, pingMs{};
    bool lobbyReady{};
    std::uint16_t cutscene{}; // the one this player is watching, 0 for none
    bool skipCutscene{};
};
struct LobbyState {
    Rules rules;
    std::array<Slot, kMaxPlayers> slots{};
    bool inMatch{};
    std::uint8_t levelIndex{}, difficulty{1};
    MapRef map{};
    bool missionComplete{};
    std::uint8_t advanceCountdownSec{}; // 0 = inactive, 1..30 = auto-advance countdown
    Playlist playlist{};
    std::uint8_t playlistIndex{};
    [[nodiscard]] bool shareKeys() const { return rules.sharedKeys || map.hoth; }
    bool campaignEnded{}; // the last mission was completed: play the ending, then the lobby
};
// What follows the current mission; empty when completing it returns to the lobby.
[[nodiscard]] std::optional<Mission> nextMission(const LobbyState& lobby);
// How many of those watching this cutscene have asked to skip it.
struct SkipTally { int ready{}, watching{}; };
[[nodiscard]] SkipTally skipTally(const LobbyState& lobby, std::uint16_t cutscene);
// The custom maps a player needs to take part in what this lobby is going to play.
[[nodiscard]] std::vector<MapRef> requiredMaps(const LobbyState& lobby);
struct LevelChange {
    std::uint8_t levelIndex{}, difficulty{};
    std::uint32_t sessionGeneration{};
    std::string levelName;
    MapRef map{};
};
struct PlayerState {
    std::uint8_t playerId{}, flags{Alive}, weaponId{}, animState{};
    std::uint32_t seq{}, timestampMs{}, incarnation{};
    Vec3 pos{}, vel{};
    Angle yaw{}, pitch{};
    std::int32_t sectorId{-1};
    std::uint16_t health{100}, shields{};
};
struct WorldInfEvent {
    std::uint8_t senderId{}, eventType{};
    std::int32_t sectorId{}, wallId{}, targetId{}, msgType{}, param{};
};
struct ElevatorState {
    std::int32_t id{};
    Fixed height{};
    std::uint8_t state{};
    bool operator==(const ElevatorState&) const = default;
};
struct ElevatorSync { std::vector<ElevatorState> elevators; };
enum class ItemKind : std::uint8_t { Key, Goal, Item, Weapon };
struct ItemKeyGoalEvent {
    std::uint8_t senderId{};
    ItemKind kind{};
    std::int32_t id{}, sectorId{}, objIndex{};
};
struct EnemyState {
    std::uint32_t enemyNetId{};
    Vec3 pos{};
    Angle yaw{};
    std::int32_t sectorId{-1};
    std::uint8_t animState{}, frame{};
    std::uint16_t hp{};
    std::uint8_t flags{};
    bool operator==(const EnemyState&) const = default;
};
struct EnemySnapshot { std::uint32_t seq{}, timestampMs{}; std::vector<EnemyState> enemies; };
struct EnemyDamageEvent {
    std::uint8_t attackerId{}, weaponId{};
    std::uint32_t enemyNetId{};
    std::uint16_t damage{};
    Vec3 hit{};
    bool killed{};
};
struct ProjectileSpawnEvent {
    std::uint8_t ownerId{}, projType{};
    Vec3 pos{}, dir{};
    Fixed speed{};
    std::uint16_t damage{};
};
struct ExplosionEvent { std::uint8_t ownerId{}, expType{}; Vec3 pos{}; std::int32_t sectorId{}; };
struct PlayerCombatEvent {
    std::uint8_t victimId{}, attackerId{kNoPlayer};
    std::uint16_t damage{};
    bool died{};
    Vec3 respawn{};
    std::int32_t respawnSector{-1};
};
struct ChatMessage { std::uint8_t senderId{}; std::string text; };
struct ReadyState { bool ready{}; };
struct SetLobbyReady { bool ready{}; };
struct UpdateProfile { Identity identity; };
struct UpdateLobbyConfig { Rules rules; std::uint8_t levelIndex{}, difficulty{1}; MapRef map{}; Playlist playlist{}; };
struct StartMatch { bool force{}; };
struct ReturnToLobby {};
struct JoinMatch {};
struct CutsceneState { std::uint16_t cutscene{}; bool skip{}; };

using Message = std::variant<DiscoveryPing, DiscoveryPong, JoinRequest, JoinAccept, JoinReject,
    Disconnect, Kick, Ping, Pong, LobbyState, LevelChange, PlayerState, WorldInfEvent,
    ElevatorSync, ItemKeyGoalEvent, EnemySnapshot, EnemyDamageEvent, ProjectileSpawnEvent,
    ExplosionEvent, PlayerCombatEvent, ChatMessage, ReadyState, SetLobbyReady, UpdateProfile, UpdateLobbyConfig, StartMatch,
    ReturnToLobby, JoinMatch, CutsceneState>;
struct Packet {
    std::uint32_t generation{};
    Message message;
};

[[nodiscard]] std::vector<std::uint8_t> encode(const Packet& packet);
[[nodiscard]] std::optional<Packet> decode(std::span<const std::uint8_t> bytes);
[[nodiscard]] bool reliable(const Message& message);
[[nodiscard]] bool validUtf8(std::string_view text);
// Safe to use as a file name: no separators, dots at the ends or device names.
[[nodiscard]] bool validMapName(std::string_view name);
[[nodiscard]] constexpr bool newer(std::uint32_t a, std::uint32_t b) {
    return a != b && (a - b) < 0x80000000u;
}
} // namespace df::net
