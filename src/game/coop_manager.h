#pragma once

#include "game/delta_filter.h"
#include "game/engine_interface.h"
#include "game/interpolation.h"
#include "net/session.h"

#include <atomic>
#include <functional>
#include <map>

namespace df::game {
class CoopManager {
public:
    CoopManager(net::CoopSession& session, IEngineBridge& engine);
    void tick(std::uint64_t nowMs);
    void shutdown();
    [[nodiscard]] LocalPlayerSnapshot local() const;
    // After losing the host mid-match: milliseconds until this peer leaves for the main menu (0: not leaving).
    [[nodiscard]] std::uint32_t hostLostMenuInMs() const { return hostLostMenuInMs_.load(std::memory_order_acquire); }
    static constexpr std::uint64_t kHostLostNoticeMs = 3000;
    using MapResolver = std::function<std::optional<std::filesystem::path>(const net::MapRef&)>;
    void setMapResolver(MapResolver resolver) { mapResolver_ = std::move(resolver); }

private:
    struct Remote {
        SnapshotInterpolator snapshots{};
        EntityHandle handle{};
        std::uint32_t incarnation{};
    };
    struct EnemyTrack {
        // Two snapshot periods behind, so one late or lost datagram does not freeze the enemy.
        SnapshotInterpolator snapshots{100, 0};
        EnemyState state;
        std::uint64_t seenAt{};
    };

    void clearWorld(bool handlesValid);
    void levelChanged(const net::LevelChange& level);
    void reconcilePlayers();
    void handleEvent(const net::SessionEvent& event);
    void applyEvent(const net::SessionEvent& event);
    void publishCaptured();
    void updateVisuals();
    void publishSnapshots();
    void updateRespawns();
    bool submit(net::Message message);
    bool updateLevel(bool hosting, bool worldReplaced);
    void updateEnemyTracks(const net::EnemySnapshot& batch, std::uint64_t receivedAt);
    void forgetRemote(std::size_t id, bool handlesValid);

    MapResolver mapResolver_;
    net::CoopSession& session_;
    IEngineBridge& engine_;
    net::SessionView view_;
    LocalPlayerSnapshot local_;
    std::array<Remote, net::kMaxPlayers> remotes_{};
    // Survives level changes so join and leave are announced once.
    std::array<std::pair<std::uint32_t, std::string>, net::kMaxPlayers> roster_{};
    std::map<std::uint32_t, EnemyTrack> enemies_;
    // Host side. Clients drop an enemy unheard for 1500 ms, and only correct an elevator
    // after being told twice, at least 250 ms apart.
    DeltaFilter<net::EnemyState> enemyDelta_{150, 500};
    DeltaFilter<net::ElevatorState> elevatorDelta_{500, 500};
    std::array<std::optional<std::uint64_t>, net::kMaxPlayers> respawnAt_{};
    std::array<bool, net::kMaxPlayers> respawnIssued_{};
    std::deque<net::SessionEvent> deferred_;
    mutable std::mutex localMutex_;
    LocalPlayerSnapshot publishedLocal_;
    std::optional<net::Rules> appliedRules_;
    std::uint64_t now_{}, nextPlayer_{}, nextWorld_{}, nextLoad_{}, lastLevelInstance_{}, requestedFromInstance_{};
    std::uint32_t generation_{}, playerSeq_{}, enemySeq_{};
    std::uint64_t hostLostMenuAt_{};
    std::atomic<std::uint32_t> hostLostMenuInMs_{};
    bool ready_{}, wasLoaded_{}, connected_{}, campaignTransition_{}, reload_{}, waitingForLoad_{}, sawUnload_{};
};
} // namespace df::game
