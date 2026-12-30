#include "net/protocol.h"

#include <algorithm>
#include <bit>
#include <concepts>
#include <type_traits>

namespace df::net {
namespace {
constexpr std::uint32_t kMagic = 0x504f4344; // DCOP
constexpr std::uint8_t kLastLevel = static_cast<std::uint8_t>(kLevelNames.size() - 1);

template<bool Reading>
class Archive {
public:
    explicit Archive(std::span<const std::uint8_t> in = {}) : in_(in) {}

    template<std::integral T> requires (!std::same_as<T, bool>)
    void value(T& v) {
        using U = std::make_unsigned_t<T>;
        if constexpr (Reading) {
            if (in_.size() < sizeof(T)) {
                ok = false;
                return;
            }
            std::uint64_t raw{};
            for (std::size_t i = 0; i < sizeof(T); ++i) {
                raw |= std::uint64_t(in_[i]) << (8 * i);
            }
            v = std::bit_cast<T>(static_cast<U>(raw));
            in_ = in_.subspan(sizeof(T));
        } else {
            const auto raw = static_cast<std::uint64_t>(static_cast<U>(v));
            for (std::size_t i = 0; i < sizeof(T); ++i) {
                out.push_back(static_cast<std::uint8_t>(raw >> (8 * i)));
            }
        }
    }

    void value(bool& v) {
        std::uint8_t raw = v;
        value(raw);
        ok &= raw <= 1;
        v = raw == 1;
    }

    template<class T> requires std::is_enum_v<T>
    void value(T& v) {
        auto raw = static_cast<std::underlying_type_t<T>>(v);
        value(raw);
        v = static_cast<T>(raw);
    }

    template<class T, std::size_t N>
    void value(std::array<T, N>& a) {
        for (auto& entry : a) value(entry);
    }

    void value(Vec3& v) { (*this)(v.x, v.y, v.z); }
    void value(Identity& v) {
        string(v.name, kMaxName);
        value(v.sprite);
        value(v.color);
        value(v.character);
        ok &= !v.name.empty() && v.sprite < kSprites.size();
    }
    void value(Rules& v) {
        (*this)(v.maxPlayers, v.friendlyFire, v.doomRespawn, v.weaponStay, v.sharedKeys, v.respawnDelaySec,
                v.cutscenes);
        ok &= v.maxPlayers >= 2 && v.maxPlayers <= kMaxPlayers && v.respawnDelaySec <= 60;
    }
    void value(Slot& v) {
        value(v.occupied);
        if (v.occupied) (*this)(v.ready, v.alive, v.lobbyReady, v.identity, v.incarnation, v.health, v.shields, v.pingMs, v.cutscene, v.skipCutscene);
    }
    void value(MapRef& v) {
        string(v.name, kMaxMapName);
        if (!ok || v.name.empty()) return;
        (*this)(v.size, v.hash, v.levels, v.hoth);
        ok &= validMapName(v.name) && v.size != 0 && v.levels != 0 && v.levels < (1u << kCampaignLevelCount);
    }
    void value(PlaylistEntry& v) { (*this)(v.level, v.map); }
    void value(Playlist& v) {
        list(v.maps, kMaxPlaylistMaps);
        list(v.entries, kMaxPlaylist);
        for (const auto& map : v.maps) ok &= map.custom();
        for (const auto& entry : v.entries) {
            ok &= entry.map == kCampaignMap ? entry.level < kLevelNames.size()
                : entry.map < v.maps.size() && v.maps[entry.map].has(entry.level);
        }
    }
    void value(ElevatorState& v) { (*this)(v.id, v.height, v.state); }
    void value(EnemyState& v) { (*this)(v.enemyNetId, v.pos, v.yaw, v.sectorId, v.animState, v.frame, v.hp, v.flags); }

    template<class... Ts>
    void operator()(Ts&... values) { (value(values), ...); }

    template<class T>
    void list(std::vector<T>& entries, std::size_t limit) {
        if (entries.size() > limit) {
            ok = false;
            return;
        }
        auto count = static_cast<std::uint8_t>(entries.size());
        value(count);
        if (!ok || count > limit) {
            ok = false;
            return;
        }
        if constexpr (Reading) entries.resize(count);
        for (auto& entry : entries) value(entry);
    }

    void string(std::string& str, std::size_t limit) {
        if (str.size() > limit) {
            ok = false;
            return;
        }
        auto length = static_cast<std::uint8_t>(str.size());
        value(length);
        if (length > limit || (Reading && in_.size() < length)) {
            ok = false;
            return;
        }
        if constexpr (Reading) {
            if (length) str.assign(reinterpret_cast<const char*>(in_.data()), length);
            else str.clear();
            in_ = in_.subspan(length);
        } else {
            out.insert(out.end(), str.begin(), str.end());
        }
        ok &= validUtf8(str);
    }

    void player(std::uint8_t& id, bool allowNone = false) {
        value(id);
        ok &= id < kMaxPlayers || (allowNone && id == kNoPlayer);
    }

    [[nodiscard]] bool finished() const { return in_.empty(); }

    bool ok{true};
    std::vector<std::uint8_t> out;
private:
    std::span<const std::uint8_t> in_;
};

template<bool R, class T>
void fields(Archive<R>& a, T& m) {
    if constexpr (std::same_as<T, DiscoveryPing> || std::same_as<T, Ping> || std::same_as<T, Pong>) {
        a(m.nonce);
    } else if constexpr (std::same_as<T, DiscoveryPong>) {
        a(m.nonce, m.protocolVersion, m.gamePort, m.levelIndex, m.playerCount, m.maxPlayers);
        a.string(m.serverName, kMaxName);
        a.string(m.levelName, 48);
        a(m.inMatch);
        a.ok &= m.gamePort != 0 && m.levelIndex <= kLastLevel && m.maxPlayers >= 2 &&
            m.maxPlayers <= kMaxPlayers && m.playerCount <= m.maxPlayers;
    } else if constexpr (std::same_as<T, JoinRequest>) {
        a(m.nonce, m.identity);
    } else if constexpr (std::same_as<T, JoinAccept>) {
        a(m.nonce);
        a.player(m.playerId);
        a.ok &= m.playerId != kHostId;
    } else if constexpr (std::same_as<T, JoinReject>) {
        a(m.nonce);
        a.string(m.reason, kMaxChat);
    } else if constexpr (std::same_as<T, Disconnect> || std::same_as<T, Kick>) {
        a.string(m.reason, kMaxChat);
    } else if constexpr (std::same_as<T, LobbyState>) {
        a(m.rules, m.slots, m.inMatch, m.levelIndex, m.difficulty, m.map, m.missionComplete, m.advanceCountdownSec,
          m.playlist, m.playlistIndex, m.campaignEnded);
        std::size_t occupied{};
        for (const auto& slot : m.slots) occupied += slot.occupied;
        a.ok &= occupied <= m.rules.maxPlayers && m.levelIndex <= kLastLevel && m.difficulty <= 2 &&
            (!m.map.custom() || m.map.has(m.levelIndex)) && m.advanceCountdownSec <= 30 &&
            (m.playlist.empty() ? m.playlistIndex == 0 : m.playlistIndex < m.playlist.size()) &&
            (m.missionComplete || m.advanceCountdownSec == 0);
    } else if constexpr (std::same_as<T, LevelChange>) {
        a(m.levelIndex, m.difficulty, m.sessionGeneration);
        a.string(m.levelName, 48);
        a(m.map);
        a.ok &= m.levelIndex <= kLastLevel && m.difficulty <= 2 && m.sessionGeneration != 0 &&
            (!m.map.custom() || m.map.has(m.levelIndex));
    } else if constexpr (std::same_as<T, PlayerState>) {
        a.player(m.playerId);
        a(m.seq, m.timestampMs, m.incarnation, m.pos, m.vel, m.yaw, m.pitch, m.sectorId, m.weaponId,
          m.animState, m.health, m.shields, m.flags);
        a.ok &= m.yaw < 16384 && m.pitch < 16384;
    } else if constexpr (std::same_as<T, WorldInfEvent>) {
        a.player(m.senderId);
        a(m.eventType, m.sectorId, m.wallId, m.targetId, m.msgType, m.param);
    } else if constexpr (std::same_as<T, ElevatorSync>) {
        a.list(m.elevators, kMaxElevators);
    } else if constexpr (std::same_as<T, ItemKeyGoalEvent>) {
        a.player(m.senderId);
        a(m.kind, m.id, m.sectorId, m.objIndex);
        a.ok &= static_cast<unsigned>(m.kind) <= static_cast<unsigned>(ItemKind::Weapon);
    } else if constexpr (std::same_as<T, EnemySnapshot>) {
        a(m.seq, m.timestampMs);
        a.list(m.enemies, kMaxEnemies);
        for (const auto& enemy : m.enemies) a.ok &= enemy.yaw < 16384;
    } else if constexpr (std::same_as<T, EnemyDamageEvent>) {
        a.player(m.attackerId);
        a(m.enemyNetId, m.damage, m.weaponId, m.hit, m.killed);
    } else if constexpr (std::same_as<T, ProjectileSpawnEvent>) {
        a.player(m.ownerId);
        a(m.projType, m.pos, m.dir, m.speed, m.damage);
    } else if constexpr (std::same_as<T, ExplosionEvent>) {
        a.player(m.ownerId);
        a(m.expType, m.pos, m.sectorId);
    } else if constexpr (std::same_as<T, PlayerCombatEvent>) {
        a.player(m.victimId);
        a.player(m.attackerId, true);
        a(m.damage, m.died, m.respawn, m.respawnSector);
    } else if constexpr (std::same_as<T, ChatMessage>) {
        a.player(m.senderId);
        a.string(m.text, kMaxChat);
        a.ok &= !m.text.empty();
    } else if constexpr (std::same_as<T, ReadyState> || std::same_as<T, SetLobbyReady>) {
        a(m.ready);
    } else if constexpr (std::same_as<T, CutsceneState>) {
        a(m.cutscene, m.skip);
    } else if constexpr (std::same_as<T, UpdateProfile>) {
        a(m.identity);
    } else if constexpr (std::same_as<T, UpdateLobbyConfig>) {
        a(m.rules, m.levelIndex, m.difficulty, m.map, m.playlist);
        a.ok &= m.levelIndex <= kLastLevel && m.difficulty <= 2 && (!m.map.custom() || m.map.has(m.levelIndex));
    } else if constexpr (std::same_as<T, StartMatch>) {
        a(m.force);
    }
}

template<std::size_t... I>
bool decodeMessage(Archive<true>& archive, std::uint8_t kind, Message& message, std::index_sequence<I...>) {
    return ((kind == I && (fields(archive, message.emplace<I>()), true)) || ...);
}
} // namespace

bool validUtf8(std::string_view text) {
    std::uint32_t cp{}, minimum{};
    unsigned remaining{};
    for (const unsigned char byte : text) {
        if (remaining) {
            if ((byte & 0xc0) != 0x80) return false;
            cp = (cp << 6) | (byte & 0x3f);
            if (--remaining == 0 &&
                (cp < minimum || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))) return false;
        } else if (byte < 0x80) {
            if (byte < 0x20 || byte == 0x7f) return false;
        } else if (byte >= 0xc2 && byte <= 0xdf) {
            cp = byte & 0x1f;
            minimum = 0x80;
            remaining = 1;
        } else if (byte >= 0xe0 && byte <= 0xef) {
            cp = byte & 0x0f;
            minimum = 0x800;
            remaining = 2;
        } else if (byte >= 0xf0 && byte <= 0xf4) {
            cp = byte & 0x07;
            minimum = 0x10000;
            remaining = 3;
        } else {
            return false;
        }
    }
    return remaining == 0;
}

bool validMapName(std::string_view name) {
    if (name.empty() || name.size() > kMaxMapName || name.front() == ' ' || name.front() == '.' ||
        name.back() == ' ' || name.back() == '.') return false;
    for (const unsigned char c : name) {
        const bool alnum = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
        if (!alnum && std::string_view(" _-.()'!&+,").find(static_cast<char>(c)) == std::string_view::npos) return false;
    }
    std::string stem(name.substr(0, name.find('.')));
    for (auto& c : stem) c = static_cast<char>(c >= 'a' && c <= 'z' ? c - 32 : c);
    if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL") return false;
    return !(stem.size() == 4 && (stem.starts_with("COM") || stem.starts_with("LPT")) && stem[3] >= '0' && stem[3] <= '9');
}

std::vector<std::uint8_t> encode(const Packet& packet) {
    Archive<false> archive;
    auto magic = kMagic;
    auto version = kProtocolVersion;
    auto kind = static_cast<std::uint8_t>(packet.message.index());
    auto generation = packet.generation;
    archive(magic, version, kind, generation);
    std::visit([&](auto copy) { fields(archive, copy); }, packet.message);
    if (!archive.ok || archive.out.size() > kMaxPacket) return {};
    return std::move(archive.out);
}

std::optional<Packet> decode(std::span<const std::uint8_t> bytes) {
    if (bytes.size() > kMaxPacket) return std::nullopt;
    Archive<true> archive(bytes);
    std::uint32_t magic{};
    std::uint16_t version{};
    std::uint8_t kind{};
    Packet packet;
    archive(magic, version, kind, packet.generation);
    if (!archive.ok || magic != kMagic || version != kProtocolVersion ||
        !decodeMessage(archive, kind, packet.message, std::make_index_sequence<std::variant_size_v<Message>>{}) ||
        !archive.ok || !archive.finished()) return std::nullopt;
    return packet;
}

bool reliable(const Message& message) {
    return !std::holds_alternative<DiscoveryPing>(message) && !std::holds_alternative<DiscoveryPong>(message) &&
        !std::holds_alternative<Ping>(message) && !std::holds_alternative<Pong>(message) &&
        !std::holds_alternative<PlayerState>(message) && !std::holds_alternative<EnemySnapshot>(message) &&
        !std::holds_alternative<ElevatorSync>(message);
}

Mission Playlist::at(std::size_t index) const {
    const auto& entry = entries.at(index);
    return {entry.level, entry.map < maps.size() ? maps[entry.map] : MapRef{}};
}

std::vector<Mission> Playlist::missions() const {
    std::vector<Mission> result;
    for (std::size_t i = 0; i < entries.size(); ++i) result.push_back(at(i));
    return result;
}

bool Playlist::add(const Mission& mission) {
    if (entries.size() >= kMaxPlaylist) return false;
    std::uint8_t slot = kCampaignMap;
    if (mission.map.custom()) {
        std::size_t i = 0;
        while (i < maps.size() && maps[i].hash != mission.map.hash) ++i;
        if (i == maps.size()) {
            if (maps.size() >= kMaxPlaylistMaps) return false;
            maps.push_back(mission.map);
        }
        slot = static_cast<std::uint8_t>(i);
    }
    entries.push_back({mission.level, slot});
    return true;
}

SkipTally skipTally(const LobbyState& lobby, std::uint16_t cutscene) {
    SkipTally tally;
    for (const auto& slot : lobby.slots) {
        if (!cutscene || !slot.occupied || slot.cutscene != cutscene) continue;
        ++tally.watching;
        tally.ready += slot.skipCutscene;
    }
    return tally;
}

std::vector<MapRef> requiredMaps(const LobbyState& lobby) {
    auto maps = lobby.playlist.maps;
    // The host can switch mid-match to a map that is not on the list.
    if (lobby.map.custom() && std::none_of(maps.begin(), maps.end(),
            [&](const MapRef& map) { return map.hash == lobby.map.hash; })) maps.push_back(lobby.map);
    return maps;
}

std::optional<Mission> nextMission(const LobbyState& lobby) {
    if (!lobby.playlist.empty()) {
        const std::size_t next = std::size_t{lobby.playlistIndex} + 1;
        if (next < lobby.playlist.size()) return lobby.playlist.at(next);
        return std::nullopt;
    }
    // A campaign, shipped or custom, carries on with its next mission. The Avenger stands alone.
    for (auto level = std::uint8_t(lobby.levelIndex + 1); level < kCampaignLevelCount; ++level) {
        if (!lobby.map.custom() || lobby.map.has(level)) return Mission{level, lobby.map};
    }
    return std::nullopt;
}
} // namespace df::net
