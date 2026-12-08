#include "game/interpolation.h"

#include <algorithm>
#include <cmath>
#include <limits>

namespace df::game {
namespace {
net::Fixed fixed(double value) {
    return static_cast<net::Fixed>(std::llround(std::clamp(value,
        double(std::numeric_limits<net::Fixed>::min()), double(std::numeric_limits<net::Fixed>::max()))));
}

net::Fixed hermite(net::Fixed a, net::Fixed b, net::Fixed va, net::Fixed vb, double t, double seconds) {
    const double t2 = t * t, t3 = t2 * t;
    const auto linear = std::lerp(double(a), double(b), t);
    if ((va == 0 && vb == 0) || a == b) return fixed(linear);
    const auto curved = (2 * t3 - 3 * t2 + 1) * a + (t3 - 2 * t2 + t) * va * seconds +
                        (-2 * t3 + 3 * t2) * b + (t3 - t2) * vb * seconds;
    return fixed(std::clamp(curved, double(std::min(a, b)), double(std::max(a, b))));
}

net::Angle angle(net::Angle a, net::Angle b, double t, int period) {
    const auto delta = (int(b % period) - int(a % period) + 3 * period / 2) % period - period / 2;
    const auto wrapped = (static_cast<int>(std::lround((a % period) + delta * t)) + period) % period;
    return static_cast<net::Angle>(wrapped);
}

bool discontinuity(const net::PlayerState& a, const net::PlayerState& b) {
    if ((a.flags & net::Alive) == 0 && (b.flags & net::Alive) != 0) return true;
    constexpr double maxGap = 48.0 * 65536;
    const double dx = double(b.pos.x) - a.pos.x;
    const double dy = double(b.pos.y) - a.pos.y;
    const double dz = double(b.pos.z) - a.pos.z;
    return dx * dx + dy * dy + dz * dz > maxGap * maxGap;
}
} // namespace

SnapshotInterpolator::SnapshotInterpolator(std::uint32_t delayMs, std::uint32_t maxExtrapolationMs,
                                           std::uint16_t anglePeriod)
    : delayMs_(delayMs), maxExtrapolationMs_(maxExtrapolationMs), anglePeriod_(std::max<std::uint16_t>(2, anglePeriod)) {}

bool SnapshotInterpolator::push(net::PlayerState state, std::uint64_t receivedAtMs) {
    const auto received = static_cast<std::int64_t>(receivedAtMs);
    std::int64_t time = state.timestampMs;
    if (!samples_.empty()) {
        const auto& last = samples_.back();
        if (!net::newer(state.seq, last.state.seq)) return false;
        const auto elapsed = state.timestampMs - last.state.timestampMs;
        if (elapsed > 500 || discontinuity(last.state, state)) {
            clear();
        } else {
            time = last.time + std::max(elapsed, 1u);
        }
    }
    const auto transit = received - time;
    if (samples_.empty()) clockOffset_ = transit;
    else clockOffset_ = std::clamp(clockOffset_, transit - 100, transit);
    samples_.push_back({state, time});
    while (samples_.size() > 32) samples_.pop_front();
    return true;
}

std::optional<net::PlayerState> SnapshotInterpolator::sample(std::uint64_t nowMs) const {
    if (samples_.empty()) return std::nullopt;
    const auto target = static_cast<std::int64_t>(nowMs) - clockOffset_ - delayMs_;
    if (target <= samples_.front().time) return samples_.front().state;
    for (std::size_t i = 1; i < samples_.size(); ++i) {
        const auto& next = samples_[i];
        if (target > next.time) continue;
        const auto& prev = samples_[i - 1];
        const double duration = double(next.time - prev.time);
        const double t = double(target - prev.time) / duration;
        auto out = t >= 1 ? next.state : prev.state;
        out.pos = {
            hermite(prev.state.pos.x, next.state.pos.x, prev.state.vel.x, next.state.vel.x, t, duration / 1000),
            hermite(prev.state.pos.y, next.state.pos.y, prev.state.vel.y, next.state.vel.y, t, duration / 1000),
            hermite(prev.state.pos.z, next.state.pos.z, prev.state.vel.z, next.state.vel.z, t, duration / 1000)
        };
        out.yaw = angle(prev.state.yaw, next.state.yaw, t, anglePeriod_);
        out.pitch = angle(prev.state.pitch, next.state.pitch, t, anglePeriod_);
        return out;
    }
    const auto& last = samples_.back();
    auto out = last.state;
    const double dt = double(std::clamp<std::int64_t>(target - last.time, 0, maxExtrapolationMs_)) / 1000;
    if (out.flags & net::Alive) {
        out.pos = {fixed(out.pos.x + out.vel.x * dt), fixed(out.pos.y + out.vel.y * dt),
                   fixed(out.pos.z + out.vel.z * dt)};
    }
    return out;
}

void SnapshotInterpolator::clear() {
    samples_.clear();
    clockOffset_ = 0;
}
} // namespace df::game
