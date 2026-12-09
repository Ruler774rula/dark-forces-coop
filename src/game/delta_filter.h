#pragma once

#include <cstdint>
#include <unordered_map>

namespace df::game {
// Picks which world states are worth sending over an unreliable channel: whatever changed,
// repeated for a moment in case a datagram is lost, plus a slow refresh of everything else
// for late joiners and for clients that drifted.
template<class State>
class DeltaFilter {
public:
    DeltaFilter(std::uint64_t repeatMs, std::uint64_t refreshMs) : repeatMs_(repeatMs), refreshMs_(refreshMs) {}

    [[nodiscard]] bool due(std::uint32_t id, const State& state, std::uint64_t now) {
        const auto [entry, fresh] = entries_.try_emplace(id, Entry{state, now, now});
        if (fresh) return true;
        auto& known = entry->second;
        if (!(known.state == state)) {
            known.state = state;
            known.changedAt = now;
        } else if (now - known.changedAt >= repeatMs_ && now - known.sentAt < refreshMs_) {
            return false;
        }
        known.sentAt = now;
        return true;
    }

    void clear() { entries_.clear(); }

private:
    struct Entry {
        State state;
        std::uint64_t changedAt, sentAt;
    };
    std::unordered_map<std::uint32_t, Entry> entries_;
    std::uint64_t repeatMs_, refreshMs_;
};
} // namespace df::game
