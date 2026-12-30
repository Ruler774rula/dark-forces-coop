#pragma once

#include "net/protocol.h"

#include <deque>

namespace df::game {
class SnapshotInterpolator {
public:
    explicit SnapshotInterpolator(std::uint32_t delayMs = 60, std::uint32_t maxExtrapolationMs = 150,
                                  std::uint16_t anglePeriod = 16384);
    bool push(net::PlayerState state, std::uint64_t receivedAtMs);
    [[nodiscard]] std::optional<net::PlayerState> sample(std::uint64_t nowMs) const;
    void clear();
private:
    struct Sample { net::PlayerState state; std::int64_t time; };
    std::deque<Sample> samples_;
    std::int64_t clockOffset_{};
    std::uint32_t delayMs_, maxExtrapolationMs_;
    std::uint16_t anglePeriod_;
};
} // namespace df::game
