#pragma once

#include "common/localization.h"
#include "common/thread_queue.h"
#include "net/udp_transport.h"

#include <thread>

namespace df::net {
enum class SessionMode { idle, browsing, hosting, joining, client, closing };

struct DiscoveredGame {
    Endpoint endpoint;
    DiscoveryPong info;
    std::uint16_t pingMs{};
    std::uint64_t lastSeen{};
};
struct SessionChatLine {
    std::string name, text;
    Color color;
    std::uint64_t receivedAt{};
    std::uint8_t senderId{};
};
// A peer that goes quiet is first reported as stalled, and dropped only after the give-up time:
// a short network dip must not end the match.
inline constexpr std::uint64_t kStallMs = 2000, kPeerTimeoutMs = 10000;

struct SessionView {
    SessionMode mode{SessionMode::idle};
    std::uint8_t localId{kNoPlayer};
    LobbyState lobby;
    LevelChange level;
    std::vector<DiscoveredGame> games;
    TransportStats traffic;
    std::deque<SessionChatLine> chat;
    std::string status;
    Text statusKey{Text::None};
    std::string statusArgument, statusReason;
    std::uint64_t epoch{};
    std::uint16_t gamePort{};
    bool matchJoined{};
    bool hostLost{}; // a client's session ended because of the host (closed, kicked, timed out)
    std::uint32_t hostSilentMs{}; // client: time since the host was last heard from
    [[nodiscard]] bool hostStalled() const { return mode == SessionMode::client && hostSilentMs >= kStallMs; }
    Endpoint server{}; // client only: where the host listens
    [[nodiscard]] bool connected() const {
        return mode == SessionMode::hosting || mode == SessionMode::client;
    }
    [[nodiscard]] std::string localizedStatus() const;
};
struct SessionEvent {
    std::uint32_t generation{};
    std::uint64_t receivedAt{};
    Message message;
    std::uint64_t epoch{};
};

std::uint64_t monotonicMilliseconds();

// Configure and start/stop the session from one owner thread. Once the worker
// starts, only it may call tick. Producers may enqueue commands from any thread.
class CoopSession {
public:
    explicit CoopSession(std::unique_ptr<IDatagramSocket> game = makeUdpSocket(),
                         std::unique_ptr<IDatagramSocket> discovery = makeUdpSocket());
    ~CoopSession();
    CoopSession(const CoopSession&) = delete;
    CoopSession& operator=(const CoopSession&) = delete;

    bool host(std::uint16_t port, Identity identity, Rules rules = {},
              std::uint8_t level = 0, std::uint8_t difficulty = 1, bool inMatch = false);
    bool join(Endpoint host, Identity identity);
    bool discover();
    bool startWorker();
    void stop();
    void tick(std::uint64_t nowMs);
    void poll(std::uint64_t nowMs) { tick(nowMs); }

    bool send(Message message);
    bool send(Message message, std::uint64_t epoch, std::uint32_t generation);
    bool kick(std::uint8_t id, std::string reason = "Removed by host");
    bool setLobbyReady(bool ready);
    bool setCutscene(std::uint16_t cutscene, bool skip);
    bool updateProfile(Identity identity);
    // A non-empty playlist wins over level and map: the match starts with its first mission.
    bool updateLobbyConfig(Rules rules, std::uint8_t level, std::uint8_t difficulty, MapRef map = {},
                           Playlist playlist = {});
    bool startMatch(bool force = false);
    bool returnToLobby();
    bool joinMatch();
    bool reportMissionComplete();
    // The host moves on to whatever follows, without a vote. False when nothing does.
    bool advanceMission();
    bool changeLevel(std::uint8_t index, std::uint8_t difficulty = 1, MapRef map = {});
    bool disconnect(std::string reason = "Left session");
    [[nodiscard]] SessionView view() const;
    std::deque<SessionEvent> drainEvents();
    std::pair<SessionView, std::deque<SessionEvent>> collect();

private:
    struct Member {
        Endpoint endpoint{};
        std::uint64_t lastSeen{}, lastPingTime{};
        std::uint32_t pingNonce{};
    };
    struct KickCommand { std::uint8_t id; std::string reason; };
    struct SendCommand { Message message; std::uint64_t epoch; std::uint32_t generation; };
    struct MissionCompleteCommand { std::uint64_t epoch; std::uint32_t generation; };
    struct AdvanceCommand { std::uint64_t epoch; std::uint32_t generation; };
    using Command = std::variant<SendCommand, KickCommand, MissionCompleteCommand, AdvanceCommand>;

    void publish();
    void emit(const Message& message);
    void logStatus(std::string status);
    void logStatus(Text key, std::string argument = {}, std::string reason = {});
    void reset();
    void finishClient(std::string reason, bool byHost = true);
    void sendTo(Endpoint endpoint, const Message& message);
    void broadcast(const Message& message, std::uint8_t exclude = kNoPlayer);
    void updateLobby();
    void handle(ReceivedPacket packet);
    void handleHost(Endpoint endpoint, Packet packet);
    void handleClient(Packet packet);
    void handleLocal(Message message);
    void admit(Endpoint endpoint, const JoinRequest& request);
    void remove(std::uint8_t id, std::string reason, bool sendKick);
    void applyLevel(LevelChange level);
    void transition(bool inMatch, std::uint8_t index, std::uint8_t difficulty, MapRef map,
                    bool campaignEnded = false);
    void evaluateMissionAdvance();
    void completeMissionAdvance();
    void applyPlayer(const PlayerState& state);
    void dispatch(Message message, std::uint8_t sender, bool hostSide);
    void discoveryTick();
    void timers();
    std::uint8_t idFor(Endpoint endpoint) const;
    std::uint8_t playerCount() const;

    UdpTransport transport_;
    std::unique_ptr<IDatagramSocket> discovery_;
    bool discoveryOpen_{};
    std::jthread worker_;
    ThreadQueue<Command> commands_;
    ThreadQueue<SessionEvent> events_{8192};
    std::vector<SessionEvent> pendingEvents_;
    mutable std::mutex viewMutex_;
    SessionView state_, published_;
    std::array<std::optional<Member>, kMaxPlayers> members_{};
    std::array<std::optional<std::uint32_t>, kMaxPlayers> playerSeqs_{};
    std::optional<std::uint32_t> enemySeq_;
    std::optional<LevelChange> pendingLevel_;
    std::vector<ItemKeyGoalEvent> persistentItems_;
    Endpoint server_{};
    Identity identity_;
    std::uint16_t gamePort_{};
    std::uint32_t joinNonce_{}, nextNonce_{}, discoveryNonce_{}, nextIncarnation_{};
    std::uint64_t now_{}, startedAt_{}, lastDiscovery_{}, nextLobby_{}, closingAt_{}, advanceDeadlineMs_{};
    bool firstTick_{true}, joinSent_{}, receivedLobby_{};
};
} // namespace df::net
