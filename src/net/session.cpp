#include "net/session.h"

#include "common/logger.h"

#include <algorithm>
#include <chrono>
#include <type_traits>
#include <utility>

namespace df::net {
namespace {
constexpr std::uint64_t kJoinTimeout = 7000;
constexpr std::uint64_t kDiscoveryInterval = 1200;
constexpr Endpoint kBroadcast{0xffffffffu, kDiscoveryPort};
constexpr Endpoint kLoopbackDiscovery{0x7f000001u, kDiscoveryPort};

std::uint16_t latency(std::uint64_t delta) {
    return static_cast<std::uint16_t>(std::min<std::uint64_t>(delta, 65535));
}

bool identityValid(const Identity& identity) {
    return !encode({0, JoinRequest{1, identity}}).empty();
}

std::string levelTitle(std::uint8_t index, const MapRef& map) {
    return map.custom() ? map.name : std::string(kLevelNames[index]);
}

bool sameItem(const ItemKeyGoalEvent& a, const ItemKeyGoalEvent& b) {
    if (a.kind != b.kind || a.id != b.id) return false;
    return a.kind == ItemKind::Key || a.kind == ItemKind::Goal ||
        (a.sectorId == b.sectorId && a.objIndex == b.objIndex);
}
Text reasonKey(std::string_view reason) {
    constexpr std::array keys{Text::SessionClosed, Text::ReliableTimeout, Text::LobbyFull, Text::JoinTimeout,
        Text::HostTimeout, Text::ConnectionTimeout, Text::RemovedByHost, Text::LeftSession,
        Text::HostClosedLobby, Text::ReturnedToMainMenu};
    for (const auto key : keys) {
        if (reason == english(key)) return key;
    }
    // Versions before localization sent these three reasons in Spanish.
    for (const auto key : {Text::RemovedByHost, Text::LeftSession, Text::HostClosedLobby}) {
        if (reason == text(key, Language::spanish)) return key;
    }
    return Text::None;
}
} // namespace

std::string SessionView::localizedStatus() const {
    if (statusKey == Text::None) return status;
    const auto key = reasonKey(statusReason);
    const auto language = gameLanguage();
    const auto* detail = key == Text::None ? statusReason.c_str() : text(key, language);
    return formatText(language, statusKey, statusArgument.c_str(), detail);
}

std::uint64_t monotonicMilliseconds() {
    return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}

CoopSession::CoopSession(std::unique_ptr<IDatagramSocket> game, std::unique_ptr<IDatagramSocket> discovery)
    : transport_(std::move(game)), discovery_(std::move(discovery)) {}

CoopSession::~CoopSession() { stop(); }

bool CoopSession::host(std::uint16_t port, Identity identity, Rules rules, std::uint8_t level,
                       std::uint8_t difficulty, bool inMatch) {
    stop();
    LobbyState lobby;
    lobby.rules = rules;
    lobby.inMatch = inMatch;
    lobby.levelIndex = level;
    lobby.difficulty = difficulty;
    if (!port || !identityValid(identity) || level >= kLevelNames.size() || difficulty > 2 ||
        encode({0, lobby}).empty()) {
        logStatus(Text::HostSettingsInvalid);
        publish();
        return false;
    }
    if (!transport_.open(port)) {
        logStatus(Text::BindGamePort, std::to_string(port));
        publish();
        return false;
    }
    discoveryOpen_ = discovery_->bind(kDiscoveryPort, true);
    gamePort_ = port;
    state_.mode = SessionMode::hosting;
    state_.localId = kHostId;
    state_.lobby = lobby;
    state_.gamePort = port;
    state_.matchJoined = inMatch;
    state_.lobby.slots[kHostId] = {true, false, true, std::move(identity), ++nextIncarnation_};
    state_.lobby.slots[kHostId].lobbyReady = true;
    applyLevel({level, difficulty, 1, kLevelNames[level]});
    logStatus(discoveryOpen_ ? Text::HostingLan : Text::HostingDirect);
    publish();
    return true;
}

bool CoopSession::join(Endpoint host, Identity identity) {
    stop();
    if (!host.port || !host.ip || !identityValid(identity) || !transport_.open(0)) {
        logStatus(Text::StartClientFailed);
        publish();
        return false;
    }
    discoveryOpen_ = discovery_->bind(0, true);
    server_ = state_.server = host;
    state_.gamePort = host.port;
    identity_ = std::move(identity);
    joinNonce_ = ++nextNonce_;
    state_.mode = SessionMode::joining;
    logStatus(Text::JoiningAddress, toString(server_));
    publish();
    return true;
}

bool CoopSession::discover() {
    stop();
    discoveryOpen_ = discovery_->bind(0, true);
    state_.mode = discoveryOpen_ ? SessionMode::browsing : SessionMode::idle;
    if (!discoveryOpen_) logStatus(Text::DiscoverySocketFailed);
    publish();
    return discoveryOpen_;
}

bool CoopSession::startWorker() {
    if (worker_.joinable() || state_.mode == SessionMode::idle) return false;
    worker_ = std::jthread([this](std::stop_token stopToken) {
        while (!stopToken.stop_requested()) {
            tick(monotonicMilliseconds());
            std::this_thread::sleep_for(std::chrono::milliseconds(4));
        }
    });
    return true;
}

void CoopSession::stop() {
    if (worker_.joinable()) {
        worker_.request_stop();
        worker_.join();
    }
    if (state_.connected()) handleLocal(Disconnect{"Session closed"});
    reset();
    publish();
}

void CoopSession::reset() {
    transport_.close();
    discovery_->close();
    discoveryOpen_ = false;
    const auto epoch = state_.epoch + 1;
    state_ = {};
    state_.epoch = epoch;
    members_ = {};
    playerSeqs_ = {};
    enemySeq_.reset();
    pendingLevel_.reset();
    persistentItems_.clear();
    firstTick_ = true;
    joinSent_ = receivedLobby_ = false;
    now_ = startedAt_ = nextLobby_ = lastDiscovery_ = closingAt_ = advanceDeadlineMs_ = 0;
    (void)commands_.drain();
    (void)events_.drain();
    pendingEvents_.clear();
    discoveryNonce_ = 0;
}

void CoopSession::tick(std::uint64_t nowMs) {
    if (state_.mode == SessionMode::idle || (!firstTick_ && nowMs < now_)) return;
    now_ = nowMs;
    if (firstTick_) {
        startedAt_ = now_;
        nextLobby_ = now_ + 1000;
        firstTick_ = false;
    }
    if (state_.mode == SessionMode::joining && !joinSent_) {
        sendTo(server_, JoinRequest{joinNonce_, identity_});
        joinSent_ = true;
    }
    if (state_.mode != SessionMode::browsing) {
        for (auto& packet : transport_.poll(now_)) handle(std::move(packet));
        for (const auto failed : transport_.takeFailures()) {
            if (state_.mode == SessionMode::hosting) {
                const auto id = idFor(failed);
                if (id != kNoPlayer) remove(id, "Reliable delivery timed out", false);
            } else if (failed == server_ && state_.mode != SessionMode::closing) {
                finishClient("Reliable delivery timed out");
            }
        }
    }
    discoveryTick();
    for (auto& command : commands_.drain()) {
        if (auto* send = std::get_if<SendCommand>(&command)) {
            if (send->epoch == state_.epoch && (send->generation == state_.level.sessionGeneration ||
                                              std::holds_alternative<Disconnect>(send->message))) {
                handleLocal(std::move(send->message));
            }
        } else if (auto* advance = std::get_if<AdvanceCommand>(&command)) {
            if (state_.mode == SessionMode::hosting && advance->epoch == state_.epoch &&
                advance->generation == state_.level.sessionGeneration && state_.lobby.inMatch &&
                nextMission(state_.lobby)) completeMissionAdvance();
        } else if (auto* mc = std::get_if<MissionCompleteCommand>(&command)) {
            if (state_.mode == SessionMode::hosting && mc->epoch == state_.epoch &&
                mc->generation == state_.level.sessionGeneration && state_.lobby.inMatch &&
                !state_.lobby.missionComplete) {
                state_.lobby.missionComplete = true;
                state_.lobby.advanceCountdownSec = 0;
                advanceDeadlineMs_ = 0;
                for (auto& slot : state_.lobby.slots) slot.lobbyReady = false;
                updateLobby();
            }
        } else if (state_.mode == SessionMode::hosting) {
            auto& kick = std::get<KickCommand>(command);
            if (kick.id > 0 && kick.id < kMaxPlayers && members_[kick.id]) remove(kick.id, std::move(kick.reason), true);
        }
    }
    timers();
    publish();
}

bool CoopSession::send(Message message) {
    std::scoped_lock lock(viewMutex_);
    if (!published_.connected()) return false;
    return send(std::move(message), published_.epoch, published_.level.sessionGeneration);
}

bool CoopSession::send(Message message, std::uint64_t epoch, std::uint32_t generation) {
    return commands_.push(SendCommand{std::move(message), epoch, generation});
}

bool CoopSession::kick(std::uint8_t id, std::string reason) {
    if (id == kHostId || id >= kMaxPlayers || encode({0, Kick{reason}}).empty()) return false;
    return commands_.push(KickCommand{id, std::move(reason)});
}

bool CoopSession::setLobbyReady(bool ready) { return send(SetLobbyReady{ready}); }

bool CoopSession::setCutscene(std::uint16_t cutscene, bool skip) { return send(CutsceneState{cutscene, skip}); }

bool CoopSession::updateProfile(Identity identity) {
    return identityValid(identity) && send(UpdateProfile{std::move(identity)});
}

bool CoopSession::updateLobbyConfig(Rules rules, std::uint8_t level, std::uint8_t difficulty, MapRef map,
                                    Playlist playlist) {
    const UpdateLobbyConfig config{rules, level, difficulty, std::move(map), std::move(playlist)};
    return !encode({0, config}).empty() && view().mode == SessionMode::hosting && send(config);
}

bool CoopSession::startMatch(bool force) {
    return view().mode == SessionMode::hosting && send(StartMatch{force});
}

bool CoopSession::returnToLobby() {
    return view().mode == SessionMode::hosting && send(ReturnToLobby{});
}

bool CoopSession::joinMatch() {
    const auto current = view();
    return current.mode == SessionMode::client && current.lobby.inMatch &&
        send(JoinMatch{}, current.epoch, current.level.sessionGeneration);
}

bool CoopSession::reportMissionComplete() {
    std::scoped_lock lock(viewMutex_);
    if (published_.mode != SessionMode::hosting || !published_.lobby.inMatch || published_.lobby.missionComplete) {
        return false;
    }
    return commands_.push(MissionCompleteCommand{published_.epoch, published_.level.sessionGeneration});
}

bool CoopSession::advanceMission() {
    std::scoped_lock lock(viewMutex_);
    if (published_.mode != SessionMode::hosting || !published_.lobby.inMatch || !nextMission(published_.lobby)) {
        return false;
    }
    return commands_.push(AdvanceCommand{published_.epoch, published_.level.sessionGeneration});
}

bool CoopSession::changeLevel(std::uint8_t index, std::uint8_t difficulty, MapRef map) {
    if (index >= kLevelNames.size() || difficulty > 2 || view().mode != SessionMode::hosting) return false;
    const LevelChange change{index, difficulty, 1, levelTitle(index, map), std::move(map)};
    return !encode({0, change}).empty() && send(change);
}

bool CoopSession::disconnect(std::string reason) {
    return !encode({0, Disconnect{reason}}).empty() && send(Disconnect{std::move(reason)});
}

SessionView CoopSession::view() const {
    std::scoped_lock lock(viewMutex_);
    return published_;
}

std::deque<SessionEvent> CoopSession::drainEvents() {
    std::scoped_lock lock(viewMutex_);
    return events_.drain();
}

std::pair<SessionView, std::deque<SessionEvent>> CoopSession::collect() {
    std::scoped_lock lock(viewMutex_);
    return {published_, events_.drain()};
}

void CoopSession::publish() {
    state_.traffic = transport_.stats();
    std::scoped_lock lock(viewMutex_);
    published_ = state_;
    for (auto& event : pendingEvents_) {
        if (!events_.push(std::move(event))) {
            Logger::instance().write(LogLevel::warning, "Game event queue full");
            break;
        }
    }
    pendingEvents_.clear();
}

void CoopSession::emit(const Message& message) {
    if (const auto* chat = std::get_if<ChatMessage>(&message)) {
        const auto& slot = state_.lobby.slots[chat->senderId];
        const auto name = slot.occupied ? slot.identity.name : std::string{};
        state_.chat.push_back({name, chat->text, slot.identity.color, now_, chat->senderId});
        if (state_.chat.size() > 100) state_.chat.pop_front();
    }
    pendingEvents_.push_back({state_.level.sessionGeneration, now_, message, state_.epoch});
}

void CoopSession::logStatus(std::string status) {
    const auto key = reasonKey(status);
    if (key != Text::None) {
        logStatus(key);
        return;
    }
    Logger::instance().write(LogLevel::info, status);
    state_.status = std::move(status);
    state_.statusKey = Text::None;
    state_.statusArgument.clear();
    state_.statusReason.clear();
}

void CoopSession::logStatus(Text key, std::string argument, std::string reason) {
    state_.status = formatText(Language::english, key, argument.c_str(), reason.c_str());
    state_.statusKey = key;
    state_.statusArgument = std::move(argument);
    state_.statusReason = std::move(reason);
    Logger::instance().write(LogLevel::info, state_.status);
}

void CoopSession::finishClient(std::string reason, bool byHost) {
    state_.hostLost = byHost && state_.mode == SessionMode::client;
    state_.hostSilentMs = 0;
    state_.mode = SessionMode::closing;
    closingAt_ = now_;
    state_.localId = kNoPlayer;
    state_.lobby = {};
    logStatus(std::move(reason));
}

void CoopSession::sendTo(Endpoint endpoint, const Message& message) {
    transport_.send(endpoint, {state_.level.sessionGeneration, message}, now_);
}

void CoopSession::broadcast(const Message& message, std::uint8_t exclude) {
    for (std::uint8_t id = 1; id < kMaxPlayers; ++id) {
        if (id != exclude && members_[id]) sendTo(members_[id]->endpoint, message);
    }
}

void CoopSession::updateLobby() {
    broadcast(state_.lobby);
    emit(state_.lobby);
}

std::uint8_t CoopSession::idFor(Endpoint endpoint) const {
    for (std::uint8_t id = 1; id < kMaxPlayers; ++id) {
        if (members_[id] && members_[id]->endpoint == endpoint) return id;
    }
    return kNoPlayer;
}

std::uint8_t CoopSession::playerCount() const {
    return static_cast<std::uint8_t>(std::count_if(state_.lobby.slots.begin(), state_.lobby.slots.end(),
        [](const Slot& slot) { return slot.occupied; }));
}

void CoopSession::admit(Endpoint endpoint, const JoinRequest& request) {
    const auto existing = idFor(endpoint);
    if (existing != kNoPlayer) return;
    std::uint8_t id = 1;
    while (id < kMaxPlayers && members_[id]) ++id;
    if (id == kMaxPlayers || playerCount() >= state_.lobby.rules.maxPlayers) {
        sendTo(endpoint, JoinReject{request.nonce, "Lobby is full"});
        transport_.retire(endpoint, now_);
        return;
    }
    members_[id] = Member{endpoint, now_, now_, 0};
    playerSeqs_[id].reset();
    state_.lobby.slots[id] = {true, false, true, request.identity, ++nextIncarnation_};
    sendTo(endpoint, JoinAccept{request.nonce, id});
    sendTo(endpoint, state_.level);
    updateLobby();
    for (const auto& item : persistentItems_) sendTo(endpoint, item);
    logStatus(Text::PlayerJoined, request.identity.name, std::to_string(id));
    if (state_.lobby.inMatch && state_.lobby.missionComplete) evaluateMissionAdvance();
}

void CoopSession::remove(std::uint8_t id, std::string reason, bool sendKick) {
    if (sendKick) sendTo(members_[id]->endpoint, Kick{reason});
    logStatus(Text::PlayerLeft, state_.lobby.slots[id].identity.name, reason);
    transport_.retire(members_[id]->endpoint, now_);
    members_[id].reset();
    playerSeqs_[id].reset();
    state_.lobby.slots[id] = {};
    updateLobby();
    if (state_.lobby.inMatch && state_.lobby.missionComplete) evaluateMissionAdvance();
}

void CoopSession::handle(ReceivedPacket packet) {
    if (state_.mode == SessionMode::hosting) {
        handleHost(packet.from, std::move(packet.packet));
    } else if (packet.from == server_ &&
               (state_.mode == SessionMode::client || state_.mode == SessionMode::joining)) {
        handleClient(std::move(packet.packet));
    }
}

void CoopSession::handleHost(Endpoint endpoint, Packet packet) {
    if (const auto* request = std::get_if<JoinRequest>(&packet.message)) {
        if (packet.generation == 0) admit(endpoint, *request);
        return;
    }
    const auto id = idFor(endpoint);
    if (id == kNoPlayer) return;
    auto& member = *members_[id];
    member.lastSeen = now_;
    if (const auto* gone = std::get_if<Disconnect>(&packet.message)) {
        remove(id, gone->reason, false);
    } else if (const auto* ping = std::get_if<Ping>(&packet.message)) {
        sendTo(endpoint, Pong{ping->nonce});
    } else if (const auto* pong = std::get_if<Pong>(&packet.message)) {
        if (member.pingNonce == pong->nonce) {
            state_.lobby.slots[id].pingMs = latency(now_ - member.lastPingTime);
            member.pingNonce = 0;
        }
    } else if (packet.generation == state_.level.sessionGeneration) {
        dispatch(std::move(packet.message), id, true);
    }
}

void CoopSession::handleClient(Packet packet) {
    if (const auto* rejection = std::get_if<JoinReject>(&packet.message)) {
        if (state_.mode == SessionMode::joining && rejection->nonce == joinNonce_) finishClient(rejection->reason);
        return;
    }
    if (const auto* accept = std::get_if<JoinAccept>(&packet.message)) {
        if (state_.mode == SessionMode::joining && accept->nonce == joinNonce_) {
            state_.localId = accept->playerId;
            state_.mode = SessionMode::client;
            members_[kHostId] = Member{server_, now_, now_, 0};
            logStatus(Text::ConnectedSlot, std::to_string(state_.localId));
        }
        return;
    }
    if (state_.mode != SessionMode::client) return;
    auto& host = *members_[kHostId];
    host.lastSeen = now_;
    if (const auto* kicked = std::get_if<Kick>(&packet.message)) {
        finishClient(kicked->reason);
    } else if (const auto* gone = std::get_if<Disconnect>(&packet.message)) {
        finishClient(gone->reason);
    } else if (const auto* ping = std::get_if<Ping>(&packet.message)) {
        sendTo(server_, Pong{ping->nonce});
    } else if (const auto* level = std::get_if<LevelChange>(&packet.message)) {
        if (level->sessionGeneration == packet.generation &&
            (state_.level.sessionGeneration == 0 || newer(packet.generation, state_.level.sessionGeneration))) {
            // Reliable delivery preserves order, but the paired lobby packet may
            // arrive on a later tick. Publish both together to the engine.
            pendingLevel_ = *level;
        }
    } else if (const auto* lobby = std::get_if<LobbyState>(&packet.message)) {
        const bool transitionPending = pendingLevel_ && pendingLevel_->sessionGeneration == packet.generation;
        if (transitionPending) {
            if (pendingLevel_->levelIndex != lobby->levelIndex || pendingLevel_->difficulty != lobby->difficulty ||
                pendingLevel_->map != lobby->map) return;
            applyLevel(std::move(*pendingLevel_));
            pendingLevel_.reset();
        }
        if (packet.generation != state_.level.sessionGeneration || packet.generation == 0) return;
        for (std::size_t id = 0; id < kMaxPlayers; ++id) {
            if (!lobby->slots[id].occupied ||
                state_.lobby.slots[id].incarnation != lobby->slots[id].incarnation) playerSeqs_[id].reset();
        }
        if (!lobby->inMatch) state_.matchJoined = false;
        else if (receivedLobby_ && !state_.lobby.inMatch) state_.matchJoined = true;
        receivedLobby_ = true;
        state_.lobby = *lobby;
        if (!lobby->inMatch) {
            state_.level.levelIndex = lobby->levelIndex;
            state_.level.difficulty = lobby->difficulty;
            state_.level.map = lobby->map;
            state_.level.levelName = levelTitle(lobby->levelIndex, lobby->map);
        }
        emit(*lobby);
    } else if (packet.generation == state_.level.sessionGeneration && packet.generation != 0) {
        dispatch(std::move(packet.message), kHostId, false);
    }
}

void CoopSession::applyLevel(LevelChange level) {
    state_.level = std::move(level);
    persistentItems_.clear();
    playerSeqs_ = {};
    enemySeq_.reset();
    for (auto& slot : state_.lobby.slots) {
        slot.ready = false;
        slot.alive = slot.occupied;
        slot.health = 100;
        slot.shields = 0;
    }
    emit(state_.level);
}

void CoopSession::transition(bool inMatch, std::uint8_t index, std::uint8_t difficulty, MapRef map,
                             bool campaignEnded) {
    // Back in the lobby the mission list starts over.
    if (!inMatch && !state_.lobby.playlist.empty()) {
        auto first = state_.lobby.playlist.at(0);
        index = first.level;
        map = std::move(first.map);
        state_.lobby.playlistIndex = 0;
    }
    state_.lobby.campaignEnded = campaignEnded;
    state_.lobby.inMatch = state_.matchJoined = inMatch;
    state_.lobby.levelIndex = index;
    state_.lobby.difficulty = difficulty;
    state_.lobby.map = map;
    state_.lobby.missionComplete = false;
    state_.lobby.advanceCountdownSec = 0;
    advanceDeadlineMs_ = 0;
    if (!inMatch) {
        state_.lobby.slots[kHostId].lobbyReady = true;
        for (std::size_t id = 1; id < kMaxPlayers; ++id) state_.lobby.slots[id].lobbyReady = false;
    } else {
        for (auto& slot : state_.lobby.slots) slot.lobbyReady = false;
    }
    auto generation = state_.level.sessionGeneration + 1;
    if (!generation) ++generation;
    applyLevel({index, difficulty, generation, levelTitle(index, map), map});
    broadcast(state_.level);
    updateLobby();
}

void CoopSession::completeMissionAdvance() {
    if (state_.mode != SessionMode::hosting || !state_.lobby.inMatch) return;
    if (auto next = nextMission(state_.lobby)) {
        if (!state_.lobby.playlist.empty()) ++state_.lobby.playlistIndex;
        transition(true, next->level, state_.lobby.difficulty, std::move(next->map));
    } else {
        const bool ended = !state_.lobby.map.custom() && state_.lobby.levelIndex == kCampaignLevelCount - 1;
        transition(false, state_.lobby.levelIndex, state_.lobby.difficulty, state_.lobby.map, ended);
    }
}

void CoopSession::evaluateMissionAdvance() {
    if (state_.mode != SessionMode::hosting || !state_.lobby.inMatch || !state_.lobby.missionComplete) return;
    std::size_t total{}, ready{};
    for (const auto& slot : state_.lobby.slots) {
        if (!slot.occupied) continue;
        ++total;
        if (slot.lobbyReady) ++ready;
    }
    if (total == 0) return;
    if (ready == total) {
        completeMissionAdvance();
        return;
    }
    if (ready * 2 >= total) {
        constexpr std::uint64_t kCountdownMs = 30000;
        if (advanceDeadlineMs_ == 0) advanceDeadlineMs_ = now_ + kCountdownMs;
        if (now_ >= advanceDeadlineMs_) {
            completeMissionAdvance();
            return;
        }
        const auto remSec = static_cast<std::uint8_t>(
            std::clamp<std::uint64_t>((advanceDeadlineMs_ - now_ + 999) / 1000, 1, 30));
        if (remSec != state_.lobby.advanceCountdownSec) {
            state_.lobby.advanceCountdownSec = remSec;
            updateLobby();
        }
    } else {
        advanceDeadlineMs_ = 0;
        if (state_.lobby.advanceCountdownSec != 0) {
            state_.lobby.advanceCountdownSec = 0;
            updateLobby();
        }
    }
}

void CoopSession::applyPlayer(const PlayerState& state) {
    auto& slot = state_.lobby.slots[state.playerId];
    slot.alive = (state.flags & Alive) != 0;
    slot.health = state.health;
    slot.shields = state.shields;
}

void CoopSession::dispatch(Message message, std::uint8_t sender, bool hostSide) {
    const bool lobbyMessage = std::holds_alternative<SetLobbyReady>(message) ||
        std::holds_alternative<CutsceneState>(message) ||
        std::holds_alternative<UpdateProfile>(message);
    if (!state_.lobby.inMatch && !lobbyMessage && !std::holds_alternative<ChatMessage>(message)) return;
    bool relay = hostSide;
    bool accepted = std::visit([&](auto& event) -> bool {
        using T = std::decay_t<decltype(event)>;
        if constexpr (std::is_same_v<T, SetLobbyReady>) {
            if (hostSide) {
                if (!state_.lobby.inMatch && sender != kHostId) {
                    state_.lobby.slots[sender].lobbyReady = event.ready;
                    updateLobby();
                } else if (state_.lobby.inMatch && state_.lobby.missionComplete &&
                           sender < kMaxPlayers && state_.lobby.slots[sender].occupied) {
                    state_.lobby.slots[sender].lobbyReady = event.ready;
                    updateLobby();
                    evaluateMissionAdvance();
                }
            }
            return false;
        } else if constexpr (std::is_same_v<T, CutsceneState>) {
            if (hostSide && sender < kMaxPlayers && state_.lobby.slots[sender].occupied) {
                state_.lobby.slots[sender].cutscene = event.cutscene;
                state_.lobby.slots[sender].skipCutscene = event.skip;
                updateLobby();
            }
            return false;
        } else if constexpr (std::is_same_v<T, UpdateProfile>) {
            if (hostSide && !state_.lobby.inMatch) {
                state_.lobby.slots[sender].identity = std::move(event.identity);
                updateLobby();
            }
            return false;
        } else if constexpr (std::is_same_v<T, ReadyState>) {
            if (!hostSide) return false;
            state_.lobby.slots[sender].ready = event.ready;
            updateLobby();
            return false;
        } else if constexpr (std::is_same_v<T, PlayerState>) {
            if (hostSide) event.playerId = sender;
            const auto& slot = state_.lobby.slots[event.playerId];
            if (!slot.occupied) return false;
            if (event.incarnation != slot.incarnation) return false;
            auto& previous = playerSeqs_[event.playerId];
            if (previous && !newer(event.seq, *previous)) return false;
            previous = event.seq;
            applyPlayer(event);
            return event.playerId != state_.localId;
        } else if constexpr (std::is_same_v<T, ChatMessage> || std::is_same_v<T, WorldInfEvent>) {
            if (hostSide) event.senderId = sender;
            return true;
        } else if constexpr (std::is_same_v<T, ItemKeyGoalEvent>) {
            if (!hostSide) return true;
            event.senderId = sender;
            if (event.kind == ItemKind::Key && !state_.lobby.rules.sharedKeys) return false;
            const bool persists = event.kind == ItemKind::Key || event.kind == ItemKind::Goal;
            if (persists) {
                if (persistentItems_.size() >= 256 || std::any_of(persistentItems_.begin(), persistentItems_.end(),
                    [&](const ItemKeyGoalEvent& previous) { return sameItem(previous, event); })) return false;
                persistentItems_.push_back(event);
            }
            return true;
        } else if constexpr (std::is_same_v<T, ProjectileSpawnEvent> || std::is_same_v<T, ExplosionEvent>) {
            if (hostSide) event.ownerId = sender;
            return true;
        } else if constexpr (std::is_same_v<T, EnemyDamageEvent>) {
            if (!hostSide) return true;
            event.attackerId = sender;
            if (sender != kHostId) {
                event.killed = false;
                relay = false;
            }
            return event.damage != 0;
        } else if constexpr (std::is_same_v<T, EnemySnapshot>) {
            if (hostSide || (enemySeq_ && !newer(event.seq, *enemySeq_))) return false;
            enemySeq_ = event.seq;
            return true;
        } else if constexpr (std::is_same_v<T, ElevatorSync>) {
            return !hostSide;
        } else if constexpr (std::is_same_v<T, PlayerCombatEvent>) {
            return !hostSide;
        }
        return false;
    }, message);

    if (accepted) {
        emit(message);
        if (relay) broadcast(message, sender);
    }
}

void CoopSession::handleLocal(Message message) {
    if (!state_.connected()) return;
    const auto id = state_.localId;
    const bool hosting = state_.mode == SessionMode::hosting;
    if (auto* gone = std::get_if<Disconnect>(&message)) {
        if (hosting) {
            for (int copy = 0; copy < 3; ++copy) broadcast(*gone); // UDP: say it more than once
        }
        else sendTo(server_, *gone);
        finishClient(gone->reason, false);
        return;
    }
    if (auto* level = std::get_if<LevelChange>(&message)) {
        if (!hosting || level->levelIndex >= kLevelNames.size() || level->difficulty > 2 ||
            (level->map.custom() && !level->map.has(level->levelIndex))) return;
        if (state_.lobby.inMatch) transition(true, level->levelIndex, level->difficulty, level->map);
        else handleLocal(UpdateLobbyConfig{state_.lobby.rules, level->levelIndex, level->difficulty, level->map});
        return;
    }
    if (const auto* config = std::get_if<UpdateLobbyConfig>(&message)) {
        if (!hosting || state_.lobby.inMatch || config->rules.maxPlayers < playerCount() ||
            encode({0, *config}).empty()) return;
        auto& lobby = state_.lobby;
        lobby.rules = config->rules;
        Mission mission{config->levelIndex, config->map};
        if (!config->playlist.empty()) mission = config->playlist.at(0);
        if (lobby.map != mission.map || lobby.playlist != config->playlist) {
            // Guests have to confirm again: they may not have the new maps.
            for (std::size_t i = 1; i < kMaxPlayers; ++i) lobby.slots[i].lobbyReady = false;
        }
        lobby.playlist = config->playlist;
        lobby.playlistIndex = 0;
        lobby.campaignEnded = false;
        lobby.map = state_.level.map = mission.map;
        lobby.levelIndex = state_.level.levelIndex = mission.level;
        lobby.difficulty = state_.level.difficulty = config->difficulty;
        state_.level.levelName = levelTitle(mission.level, mission.map);
        updateLobby();
        return;
    }
    if (const auto* start = std::get_if<StartMatch>(&message)) {
        if (hosting && !state_.lobby.inMatch && (start->force ||
            std::all_of(state_.lobby.slots.begin() + 1, state_.lobby.slots.end(),
                [](const Slot& slot) { return !slot.occupied || slot.lobbyReady; }))) {
            auto mission = state_.lobby.playlist.empty()
                ? Mission{state_.lobby.levelIndex, state_.lobby.map} : state_.lobby.playlist.at(0);
            state_.lobby.playlistIndex = 0;
            transition(true, mission.level, state_.lobby.difficulty, std::move(mission.map));
        }
        return;
    }
    if (std::holds_alternative<ReturnToLobby>(message)) {
        if (hosting && state_.lobby.inMatch) transition(false, state_.lobby.levelIndex, state_.lobby.difficulty, state_.lobby.map);
        return;
    }
    if (std::holds_alternative<JoinMatch>(message)) {
        if (!hosting && state_.lobby.inMatch) state_.matchJoined = true;
        return;
    }
    if (std::holds_alternative<CutsceneState>(message)) {
        if (hosting) dispatch(std::move(message), id, true);
        else sendTo(server_, message);
        return;
    }
    if (std::holds_alternative<SetLobbyReady>(message)) {
        const bool canVote = !state_.lobby.inMatch || state_.lobby.missionComplete;
        if (!canVote || encode({0, message}).empty()) return;
        if (hosting) dispatch(std::move(message), id, true);
        else sendTo(server_, message);
        return;
    }
    if (std::holds_alternative<UpdateProfile>(message)) {
        if (state_.lobby.inMatch || encode({0, message}).empty()) return;
        if (hosting) dispatch(std::move(message), id, true);
        else sendTo(server_, message);
        return;
    }
    if (!state_.matchJoined && !std::holds_alternative<ChatMessage>(message)) return;

    bool allowed = std::visit([&](auto& event) -> bool {
        using T = std::decay_t<decltype(event)>;
        if constexpr (std::is_same_v<T, PlayerState>) {
            event.playerId = id;
            event.incarnation = state_.lobby.slots[id].incarnation;
            if (encode({state_.level.sessionGeneration, event}).empty()) return false;
            applyPlayer(event);
            if (hosting) broadcast(event);
            return !hosting;
        } else if constexpr (std::is_same_v<T, ChatMessage>) {
            event.senderId = id;
            if (encode({state_.level.sessionGeneration, event}).empty()) return false;
            emit(event);
            if (hosting) broadcast(event);
            return !hosting;
        } else if constexpr (std::is_same_v<T, ReadyState>) {
            if (hosting) {
                state_.lobby.slots[id].ready = event.ready;
                updateLobby();
            }
            return !hosting;
        } else if constexpr (std::is_same_v<T, WorldInfEvent> || std::is_same_v<T, ItemKeyGoalEvent>) {
            event.senderId = id;
        } else if constexpr (std::is_same_v<T, ProjectileSpawnEvent> || std::is_same_v<T, ExplosionEvent>) {
            event.ownerId = id;
        } else if constexpr (std::is_same_v<T, EnemyDamageEvent>) {
            if (!hosting) event.attackerId = id;
        } else if constexpr (std::is_same_v<T, EnemySnapshot> || std::is_same_v<T, ElevatorSync> ||
                             std::is_same_v<T, PlayerCombatEvent>) {
            if (hosting) broadcast(event);
            return false;
        } else {
            return false;
        }
        return true;
    }, message);
    if (!allowed || encode({state_.level.sessionGeneration, message}).empty()) return;
    if (!hosting) sendTo(server_, message);
    else if (std::holds_alternative<EnemyDamageEvent>(message)) broadcast(message);
    else if (auto* item = std::get_if<ItemKeyGoalEvent>(&message)) {
        // Keep shared progression for late joiners. Host gameplay already applied the event.
        const bool sharedProgress = item->kind == ItemKind::Goal ||
            (item->kind == ItemKind::Key && state_.lobby.rules.sharedKeys);
        if (item->kind == ItemKind::Key && !state_.lobby.rules.sharedKeys) return;
        if (sharedProgress) {
            if (persistentItems_.size() >= 256 || std::any_of(persistentItems_.begin(), persistentItems_.end(),
                [&](const ItemKeyGoalEvent& previous) { return sameItem(previous, *item); })) return;
            persistentItems_.push_back(*item);
        }
        broadcast(message);
    } else {
        broadcast(message);
    }
}

void CoopSession::discoveryTick() {
    if (!discoveryOpen_ || state_.mode == SessionMode::closing) return;
    if (state_.mode != SessionMode::hosting && (!discoveryNonce_ || now_ - lastDiscovery_ >= kDiscoveryInterval)) {
        discoveryNonce_ = ++nextNonce_;
        lastDiscovery_ = now_;
        const auto bytes = encode({0, DiscoveryPing{discoveryNonce_}});
        discovery_->send(kBroadcast, bytes);
        discovery_->send(kLoopbackDiscovery, bytes);
    }
    for (unsigned count = 0; count < 64; ++count) {
        auto datagram = discovery_->receive();
        if (!datagram) break;
        auto packet = decode(datagram->bytes);
        if (!packet || packet->generation != 0) continue;
        if (state_.mode == SessionMode::hosting) {
            const auto* ping = std::get_if<DiscoveryPing>(&packet->message);
            if (!ping) continue;
            const DiscoveryPong pong{ping->nonce, kProtocolVersion, gamePort_, state_.level.levelIndex,
                playerCount(), state_.lobby.rules.maxPlayers, state_.lobby.slots[0].identity.name,
                state_.level.levelName, state_.lobby.inMatch};
            const auto bytes = encode({0, pong});
            discovery_->send(datagram->from, bytes);
        } else if (auto* pong = std::get_if<DiscoveryPong>(&packet->message);
                   pong && pong->nonce == discoveryNonce_ && pong->protocolVersion == kProtocolVersion) {
            constexpr std::uint32_t kLoopbackIp = 0x7F000001u;
            Endpoint endpoint{datagram->from.ip, pong->gamePort};
            auto entry = std::find_if(state_.games.begin(), state_.games.end(),
                [&](const DiscoveredGame& game) { return game.endpoint == endpoint; });
            if (entry == state_.games.end()) {
                // Dedupe loopback alias (127.0.0.1) against a real LAN interface for the same host.
                const auto alias = std::find_if(state_.games.begin(), state_.games.end(),
                    [&](const DiscoveredGame& game) {
                        return game.endpoint.port == endpoint.port &&
                               game.info.serverName == pong->serverName &&
                               (game.endpoint.ip == kLoopbackIp) != (endpoint.ip == kLoopbackIp);
                    });
                if (alias != state_.games.end()) {
                    if (endpoint.ip == kLoopbackIp) {
                        alias->lastSeen = now_;
                        continue;
                    }
                    entry = alias; // Upgrade loopback entry to the real LAN IP.
                }
            }
            DiscoveredGame game{endpoint, std::move(*pong), latency(now_ - lastDiscovery_), now_};
            if (entry != state_.games.end()) *entry = std::move(game);
            else if (state_.games.size() < 64) state_.games.push_back(std::move(game));
        }
    }
    std::erase_if(state_.games, [&](const DiscoveredGame& game) { return now_ - game.lastSeen >= 4500; });
}

void CoopSession::timers() {
    if (state_.mode == SessionMode::hosting) {
        for (std::uint8_t id = 1; id < kMaxPlayers; ++id) {
            if (!members_[id]) continue;
            auto& member = *members_[id];
            if (now_ - member.lastSeen >= kPeerTimeoutMs) {
                remove(id, "Connection timed out", false);
            } else if (now_ - member.lastPingTime >= 1000) {
                member.lastPingTime = now_;
                member.pingNonce = ++nextNonce_;
                sendTo(member.endpoint, Ping{member.pingNonce});
            }
        }
        if (state_.lobby.inMatch && state_.lobby.missionComplete) {
            evaluateMissionAdvance();
        }
        if (now_ >= nextLobby_) {
            nextLobby_ = now_ + 1000;
            broadcast(state_.lobby);
        }
    } else if (state_.mode == SessionMode::joining && now_ - startedAt_ >= kJoinTimeout) {
        finishClient("Join timed out");
    } else if (state_.mode == SessionMode::client) {
        const auto silent = now_ - members_[kHostId]->lastSeen;
        state_.hostSilentMs = static_cast<std::uint32_t>(std::min<std::uint64_t>(silent, 0xFFFFFFFF));
        if (silent >= kPeerTimeoutMs) finishClient("Host connection timed out");
    } else if (state_.mode == SessionMode::closing && now_ - closingAt_ >= 1800) {
        auto status = std::move(state_.status);
        const auto key = state_.statusKey;
        auto argument = std::move(state_.statusArgument);
        auto reason = std::move(state_.statusReason);
        reset();
        state_.status = std::move(status);
        state_.statusKey = key;
        state_.statusArgument = std::move(argument);
        state_.statusReason = std::move(reason);
        discoveryOpen_ = discovery_->bind(0, true);
        if (discoveryOpen_) state_.mode = SessionMode::browsing;
    }
}
} // namespace df::net
