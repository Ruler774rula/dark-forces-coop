// Deterministic in-process UDP harness plus real-socket helpers used by the
// session and coordinator tests. The bus models one flat LAN: datagrams are
// queued per UDP port, and transport frames can be dropped, duplicated or
// reordered to exercise the reliability layer without real timing.
#pragma once

#include "net/session.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <thread>
#include <utility>
#include <vector>

namespace dftest {

inline constexpr std::uint32_t kLoopbackIp = 0x7f000001u;

struct Bus {
    struct Held {
        std::uint32_t fromIp{kLoopbackIp};
        std::uint16_t from{};
        df::net::Endpoint to{};
        std::vector<std::uint8_t> bytes;
        unsigned copies{1};
        unsigned framesLeft{0};
    };

    struct Policy {
        unsigned dropEvery{};
        unsigned duplicateEvery{};
        unsigned reorderEvery{};
        unsigned reorderFrames{2};
        bool dropDatagrams{}; // unreliable transport frames never arrive
    };

    std::map<std::uint16_t, std::deque<df::net::Datagram>> queues;
    std::deque<Held> held;
    Policy policy;
    unsigned reliableFrames{};

    std::uint16_t allocatePort() {
        static std::uint16_t next = 41000;
        for (;;) {
            const auto port = next++;
            if (port == df::net::kGamePort || port == df::net::kDiscoveryPort) continue;
            if (!queues.contains(port)) return port;
        }
    }

    void enqueue(std::uint16_t from, df::net::Endpoint to, const std::vector<std::uint8_t>& bytes,
                 std::uint32_t fromIp = kLoopbackIp) {
        const auto entry = queues.find(to.port);
        if (entry == queues.end()) return;
        entry->second.push_back({{fromIp, from}, bytes});
    }

    static bool transportFrame(const std::vector<std::uint8_t>& bytes) {
        return bytes.size() >= 13 && bytes[0] == 'D' && bytes[1] == 'F' && bytes[2] == 'P' &&
            bytes[3] == '1';
    }

    void ageHeld() {
        for (auto entry = held.begin(); entry != held.end();) {
            if (entry->framesLeft > 0) --entry->framesLeft;
            if (entry->framesLeft == 0) {
                for (unsigned copy = 0; copy < entry->copies; ++copy) {
                    enqueue(entry->from, entry->to, entry->bytes, entry->fromIp);
                }
                entry = held.erase(entry);
            } else {
                ++entry;
            }
        }
    }

    void flushHeld() {
        while (!held.empty()) {
            auto entry = std::move(held.front());
            held.pop_front();
            for (unsigned copy = 0; copy < entry.copies; ++copy) {
                enqueue(entry.from, entry.to, entry.bytes, entry.fromIp);
            }
        }
    }

    void send(std::uint16_t from, df::net::Endpoint to, const std::vector<std::uint8_t>& bytes,
              std::uint32_t fromIp = kLoopbackIp) {
        if (!transportFrame(bytes) || bytes[4] != 1) { // 1 = reliable frame
            if (transportFrame(bytes) && bytes[4] == 0 && policy.dropDatagrams) return; // lost datagram
            enqueue(from, to, bytes, fromIp);
            return;
        }
        const auto index = ++reliableFrames;
        if (policy.dropEvery && index % policy.dropEvery == 0) return; // lost in flight
        const bool duplicate = policy.duplicateEvery && index % policy.duplicateEvery == 0;
        if (policy.reorderEvery && index % policy.reorderEvery == 0) {
            held.push_back({fromIp, from, to, bytes, duplicate ? 2u : 1u, policy.reorderFrames});
        } else {
            enqueue(from, to, bytes, fromIp);
            if (duplicate) enqueue(from, to, bytes, fromIp);
        }
        ageHeld();
    }
};

class FakeSocket final : public df::net::IDatagramSocket {
public:
    explicit FakeSocket(Bus& bus) : bus_(bus) {}
    ~FakeSocket() override { close(); }

    bool bind(std::uint16_t port, bool) override {
        close();
        port_ = port ? port : bus_.allocatePort();
        bus_.queues.try_emplace(port_);
        return true;
    }

    void close() override {
        if (!port_) return;
        bus_.queues.erase(port_);
        port_ = 0;
    }

    bool send(df::net::Endpoint to, std::span<const std::uint8_t> bytes) override {
        bus_.send(port_, to, {bytes.begin(), bytes.end()}, sourceIp(to));
        return true;
    }

    std::optional<df::net::Datagram> receive() override {
        const auto entry = bus_.queues.find(port_);
        if (entry == bus_.queues.end() || entry->second.empty()) return std::nullopt;
        auto datagram = std::move(entry->second.front());
        entry->second.pop_front();
        return datagram;
    }

    [[nodiscard]] std::uint16_t port() const { return port_; }

    // Which source address the bus reports for this socket's datagrams. Default
    // is loopback; a test can advertise a LAN alias per destination.
    std::function<std::uint32_t(df::net::Endpoint)> sourceIp = [](df::net::Endpoint) {
        return kLoopbackIp;
    };

private:
    Bus& bus_;
    std::uint16_t port_{};
};

struct Node {
    FakeSocket* game{};
    FakeSocket* discovery{};
    std::unique_ptr<df::net::CoopSession> session;
};

inline std::unique_ptr<Node> makeNode(Bus& bus) {
    auto node = std::make_unique<Node>();
    auto game = std::make_unique<FakeSocket>(bus);
    auto discovery = std::make_unique<FakeSocket>(bus);
    node->game = game.get();
    node->discovery = discovery.get();
    node->session = std::make_unique<df::net::CoopSession>(std::move(game), std::move(discovery));
    return node;
}

// Virtual clock: every session and manager sees the same monotonically
// increasing millisecond value. 5 ms steps leave room for retry timers.
struct Sim {
    Bus bus;
    std::uint64_t now{1'000'000};

    void tick(const std::vector<Node*>& nodes) {
        for (auto* node : nodes) node->session->tick(now);
        bus.flushHeld();
    }

    void drive(unsigned durationMs, const std::vector<Node*>& nodes, unsigned stepMs = 5) {
        for (unsigned elapsed = 0; elapsed <= durationMs; elapsed += stepMs) {
            tick(nodes);
            now += stepMs;
        }
    }
};

inline std::vector<df::net::CoopSession*> sessionsOf(const std::vector<Node*>& nodes) {
    std::vector<df::net::CoopSession*> result;
    result.reserve(nodes.size());
    for (auto* node : nodes) result.push_back(node->session.get());
    return result;
}

inline std::vector<df::net::CoopSession*> sessionsOf(const std::vector<std::unique_ptr<Node>>& nodes) {
    std::vector<df::net::CoopSession*> result;
    result.reserve(nodes.size());
    for (const auto& node : nodes) result.push_back(node->session.get());
    return result;
}

inline void realDrive(unsigned durationMs, const std::vector<df::net::CoopSession*>& sessions) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(durationMs);
    while (std::chrono::steady_clock::now() < deadline) {
        const auto now = df::net::monotonicMilliseconds();
        for (auto* session : sessions) session->tick(now);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

template<class Predicate>
bool realDriveUntil(Predicate done, unsigned maxMs, const std::vector<df::net::CoopSession*>& sessions) {
    const auto started = std::chrono::steady_clock::now();
    for (;;) {
        if (done()) return true;
        if (std::chrono::steady_clock::now() - started > std::chrono::milliseconds(maxMs)) return done();
        const auto now = df::net::monotonicMilliseconds();
        for (auto* session : sessions) session->tick(now);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

inline std::uint8_t occupiedSlots(const df::net::LobbyState& lobby) {
    std::uint8_t count{};
    for (const auto& slot : lobby.slots) {
        if (slot.occupied) ++count;
    }
    return count;
}

inline df::net::Identity identity(std::string name, std::uint8_t sprite = 0,
                                  df::net::Color color = {79, 212, 226}) {
    return {std::move(name), sprite, color};
}

inline df::net::Vec3 vec(std::int32_t x, std::int32_t y, std::int32_t z) { return {x, y, z}; }

inline bool sameVec(const df::net::Vec3& a, const df::net::Vec3& b) {
    return a.x == b.x && a.y == b.y && a.z == b.z;
}

inline bool sameIdentity(const df::net::Identity& a, const df::net::Identity& b) {
    return a.name == b.name && a.sprite == b.sprite && a.color == b.color;
}

// Host + N clients over the fake bus. The host always listens on kGamePort.
struct Lobby {
    Sim sim;
    std::unique_ptr<Node> host;
    std::vector<std::unique_ptr<Node>> clients;

    void startHost(df::net::Identity hostIdentity = identity("Host"), df::net::Rules rules = {},
                   std::uint8_t level = 0, std::uint8_t difficulty = 1) {
        host = makeNode(sim.bus);
        host->session->host(df::net::kGamePort, std::move(hostIdentity), rules, level, difficulty);
    }

    Node* addClient(df::net::Identity clientIdentity) {
        clients.push_back(makeNode(sim.bus));
        auto* node = clients.back().get();
        node->session->join({0x7f000001u, df::net::kGamePort}, std::move(clientIdentity));
        return node;
    }

    std::vector<Node*> nodes() {
        std::vector<Node*> all{host.get()};
        for (auto& client : clients) all.push_back(client.get());
        return all;
    }

    void drive(unsigned durationMs, unsigned stepMs = 5) { sim.drive(durationMs, nodes(), stepMs); }
};

} // namespace dftest
