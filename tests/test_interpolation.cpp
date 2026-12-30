// Snapshot interpolation tests: sample timing, velocity-aware smoothing,
// extrapolation clamping, 14-bit yaw wraparound and sample bookkeeping.
#include "test_framework.h"

#include "game/interpolation.h"

#include <cstdint>
#include <optional>

using df::game::SnapshotInterpolator;
using df::net::Alive;
using df::net::Fixed;
using df::net::PlayerState;

namespace {

constexpr Fixed one = 65536; // 1.0 in 16.16 fixed point

PlayerState makeState(std::uint32_t seq, std::uint32_t timestampMs, Fixed x, Fixed y = 0,
                      Fixed z = 0) {
    PlayerState state;
    state.seq = seq;
    state.timestampMs = timestampMs;
    state.pos = {x, y, z};
    state.flags = Alive;
    return state;
}

// Feeds samples at their own timestamps so the measured clock offset is zero
// and sample(t) targets the raw sample timeline. Samples stay within 500 ms of
// each other because larger gaps are treated as discontinuities by design.
struct Timeline {
    SnapshotInterpolator interpolator{0, 150};

    void add(PlayerState state) {
        const bool accepted = interpolator.push(state, state.timestampMs);
        ++dftest::state().checks;
        if (!accepted) dftest::reportFailure(__FILE__, __LINE__, "timeline rejected a forward sample");
    }

    [[nodiscard]] std::optional<PlayerState> at(std::uint32_t now) const {
        return interpolator.sample(now);
    }
};

} // namespace

TEST("empty interpolator has no sample") {
    SnapshotInterpolator interpolator;
    CHECK_FALSE(interpolator.sample(0).has_value());
    CHECK_FALSE(interpolator.sample(123456).has_value());
}

TEST("midpoint between two samples is a linear blend") {
    Timeline timeline;
    timeline.add(makeState(1, 1000, 0));
    timeline.add(makeState(2, 1500, 10 * one));
    const auto midpoint = timeline.at(1250);
    REQUIRE(midpoint.has_value());
    CHECK_EQ(midpoint->pos.x, 5 * one);
    CHECK_EQ(midpoint->seq, 1u); // carried from the earlier sample
    const auto quarter = timeline.at(1125);
    REQUIRE(quarter.has_value());
    CHECK_EQ(quarter->pos.x, 2 * one + one / 2); // 2.5 units
    const auto threeQuarters = timeline.at(1375);
    REQUIRE(threeQuarters.has_value());
    CHECK_EQ(threeQuarters->pos.x, 7 * one + one / 2); // 7.5 units
}

TEST("exact sample timestamps return the stored state") {
    Timeline timeline;
    timeline.add(makeState(1, 1000, 0));
    timeline.add(makeState(2, 1250, 10 * one));
    timeline.add(makeState(3, 1500, 20 * one));
    const auto first = timeline.at(1000);
    REQUIRE(first.has_value());
    CHECK_EQ(first->pos.x, 0);
    CHECK_EQ(first->seq, 1u);
    const auto second = timeline.at(1250);
    REQUIRE(second.has_value());
    CHECK_EQ(second->pos.x, 10 * one);
    CHECK_EQ(second->seq, 2u);
    const auto third = timeline.at(1500);
    REQUIRE(third.has_value());
    CHECK_EQ(third->pos.x, 20 * one);
    CHECK_EQ(third->seq, 3u);
}

TEST("samples before the first timestamp clamp to the first sample") {
    Timeline timeline;
    timeline.add(makeState(1, 5000, 42 * one));
    timeline.add(makeState(2, 5500, 84 * one));
    const auto before = timeline.at(0);
    REQUIRE(before.has_value());
    CHECK_EQ(before->pos.x, 42 * one);
    const auto exactly = timeline.at(5000);
    REQUIRE(exactly.has_value());
    CHECK_EQ(exactly->pos.x, 42 * one);
}

TEST("after the last sample the state extrapolates with velocity") {
    Timeline timeline;
    auto first = makeState(1, 1000, 0);
    first.vel.x = 10 * one; // 10 units per second
    auto last = makeState(2, 1500, 0);
    last.vel.x = 10 * one;
    timeline.add(first);
    timeline.add(last);
    const auto at150 = timeline.at(1650);
    REQUIRE(at150.has_value());
    CHECK_EQ(at150->pos.x, 10 * one * 15 / 100); // 1.5 units
    const auto at60 = timeline.at(1560);
    REQUIRE(at60.has_value());
    CHECK_EQ(at60->pos.x, 39322); // round(655360 * 0.06)
}

TEST("extrapolation never grows past the configured window") {
    Timeline timeline; // 150 ms window
    auto first = makeState(1, 1000, 0);
    first.vel.x = 10 * one;
    auto last = makeState(2, 1500, 0);
    last.vel.x = 10 * one;
    timeline.add(first);
    timeline.add(last);
    const auto clamped = timeline.at(1500 + 150);
    REQUIRE(clamped.has_value());
    CHECK_EQ(clamped->pos.x, 10 * one * 15 / 100);
    for (const std::uint32_t now : {5000u, 60000u, 1000000u}) {
        const auto far = timeline.at(now);
        REQUIRE(far.has_value());
        CHECK_EQ(far->pos.x, clamped->pos.x);
    }
}

TEST("dead players are never extrapolated") {
    Timeline timeline;
    auto first = makeState(1, 1000, 5 * one);
    auto last = makeState(2, 1500, 5 * one);
    last.flags = 0; // not Alive
    last.vel.x = 100 * one;
    timeline.add(first);
    timeline.add(last);
    const auto far = timeline.at(9000);
    REQUIRE(far.has_value());
    CHECK_EQ(far->pos.x, 5 * one);
    CHECK_EQ(far->flags, 0);
}

TEST("velocity-aware interpolation curves but stays inside the endpoints") {
    Timeline timeline;
    auto first = makeState(1, 1000, 0);
    first.vel.x = 1 * one; // leading edge moving right
    auto last = makeState(2, 1500, 1 * one);
    last.vel.x = -1 * one; // braking to a stop
    timeline.add(first);
    timeline.add(last);
    for (std::uint32_t now = 1000; now <= 1500; now += 25) {
        const auto sample = timeline.at(now);
        REQUIRE(sample.has_value());
        CHECK_GE(sample->pos.x, 0);
        CHECK_LE(sample->pos.x, 1 * one);
    }
    const auto middle = timeline.at(1250);
    REQUIRE(middle.has_value());
    CHECK_GT(middle->pos.x, 0); // velocity pulls the curve ahead of the straight line
    CHECK_NE(middle->pos.x, one / 2);
}

TEST("yaw wraps the shortest way across the 0/16384 boundary both directions") {
    {
        Timeline timeline;
        auto a = makeState(1, 1000, 0);
        a.yaw = 16374;
        auto b = makeState(2, 1500, 0);
        b.yaw = 10;
        timeline.add(a);
        timeline.add(b);
        const auto quarter = timeline.at(1125);
        REQUIRE(quarter.has_value());
        CHECK_EQ(quarter->yaw, 16379); // +5, through the boundary
        const auto middle = timeline.at(1250);
        REQUIRE(middle.has_value());
        CHECK_EQ(middle->yaw, 0);
        const auto late = timeline.at(1375);
        REQUIRE(late.has_value());
        CHECK_EQ(late->yaw, 5);
    }
    {
        Timeline timeline;
        auto a = makeState(1, 1000, 0);
        a.yaw = 10;
        auto b = makeState(2, 1500, 0);
        b.yaw = 16374;
        timeline.add(a);
        timeline.add(b);
        const auto middle = timeline.at(1250);
        REQUIRE(middle.has_value());
        CHECK_EQ(middle->yaw, 0);
        const auto quarter = timeline.at(1125);
        REQUIRE(quarter.has_value());
        CHECK_EQ(quarter->yaw, 5); // 10 - 5, wraps downward
        const auto late = timeline.at(1375);
        REQUIRE(late.has_value());
        CHECK_EQ(late->yaw, 16379);
    }
    {
        Timeline timeline;
        auto a = makeState(1, 1000, 0);
        a.yaw = 16300;
        auto b = makeState(2, 1500, 0);
        b.yaw = 100;
        timeline.add(a);
        timeline.add(b);
        const auto middle = timeline.at(1250);
        REQUIRE(middle.has_value());
        CHECK_EQ(middle->yaw, 8); // 16384 + 8 after wrapping
    }
    {
        Timeline timeline;
        auto a = makeState(1, 1000, 0);
        a.yaw = 100;
        auto b = makeState(2, 1500, 0);
        b.yaw = 16300;
        timeline.add(a);
        timeline.add(b);
        const auto middle = timeline.at(1250);
        REQUIRE(middle.has_value());
        CHECK_EQ(middle->yaw, 8);
    }
}

TEST("custom angle period supports degrees") {
    SnapshotInterpolator interpolator{0, 150, 360};
    auto a = makeState(1, 1000, 0);
    a.yaw = 350;
    auto b = makeState(2, 1500, 0);
    b.yaw = 10;
    REQUIRE(interpolator.push(a, 1000));
    REQUIRE(interpolator.push(b, 1500));
    const auto middle = interpolator.sample(1250);
    REQUIRE(middle.has_value());
    CHECK_EQ(middle->yaw, 0);
    const auto quarter = interpolator.sample(1125);
    REQUIRE(quarter.has_value());
    CHECK_EQ(quarter->yaw, 355);
}

TEST("pitch interpolates on the same period") {
    Timeline timeline;
    auto a = makeState(1, 1000, 0);
    a.pitch = 1000;
    auto b = makeState(2, 1500, 0);
    b.pitch = 3000;
    timeline.add(a);
    timeline.add(b);
    const auto middle = timeline.at(1250);
    REQUIRE(middle.has_value());
    CHECK_EQ(middle->pitch, 2000);
}

TEST("out-of-order and duplicate samples are rejected") {
    SnapshotInterpolator interpolator{0, 150};
    CHECK(interpolator.push(makeState(5, 1000, 7 * one), 1000));
    CHECK_FALSE(interpolator.push(makeState(5, 1200, 8 * one), 1200)); // duplicate sequence
    CHECK_FALSE(interpolator.push(makeState(4, 1200, 8 * one), 1200)); // older sequence
    CHECK(interpolator.push(makeState(6, 1400, 9 * one), 1400));
    const auto latest = interpolator.sample(1400);
    REQUIRE(latest.has_value());
    CHECK_EQ(latest->pos.x, 9 * one);
}

TEST("clear drops the timeline and accepts a lower sequence") {
    SnapshotInterpolator interpolator{0, 150};
    REQUIRE(interpolator.push(makeState(10, 1000, 3 * one), 1000));
    interpolator.clear();
    CHECK_FALSE(interpolator.sample(1000).has_value());
    CHECK(interpolator.push(makeState(1, 2000, 4 * one), 2000)); // sequence resets
    const auto sample = interpolator.sample(2000);
    REQUIRE(sample.has_value());
    CHECK_EQ(sample->pos.x, 4 * one);
}

TEST("a teleport starts a fresh timeline instead of interpolating across") {
    SnapshotInterpolator interpolator{0, 150};
    REQUIRE(interpolator.push(makeState(1, 1000, 0), 1000));
    REQUIRE(interpolator.push(makeState(2, 1100, 500 * one), 1100));
    // The stale pre-teleport sample is gone: sampling between the two
    // timestamps can only return the teleported position.
    const auto at1050 = interpolator.sample(1050);
    REQUIRE(at1050.has_value());
    CHECK_EQ(at1050->pos.x, 500 * one);
    const auto at1100 = interpolator.sample(1100);
    REQUIRE(at1100.has_value());
    CHECK_EQ(at1100->pos.x, 500 * one);
}

TEST("a long timestamp gap starts a fresh timeline") {
    SnapshotInterpolator interpolator{0, 150};
    REQUIRE(interpolator.push(makeState(1, 1000, 1 * one), 1000));
    REQUIRE(interpolator.push(makeState(2, 2000, 2 * one), 2000)); // > 500 ms gap
    const auto between = interpolator.sample(1500);
    REQUIRE(between.has_value());
    CHECK_EQ(between->pos.x, 2 * one);
}

TEST("network delay shifts the sample clock by the measured offset") {
    SnapshotInterpolator interpolator{60, 150};
    REQUIRE(interpolator.push(makeState(1, 1000, 0), 5000));
    REQUIRE(interpolator.push(makeState(2, 1100, 10 * one), 5100));
    const auto exact = interpolator.sample(5160); // 5160 - 4000 offset - 60 delay = 1100
    REQUIRE(exact.has_value());
    CHECK_EQ(exact->pos.x, 10 * one);
    const auto earlier = interpolator.sample(5110); // target 1050
    REQUIRE(earlier.has_value());
    CHECK_EQ(earlier->pos.x, 5 * one);
}

TEST("identical timestamps still advance the timeline") {
    SnapshotInterpolator interpolator{0, 150};
    REQUIRE(interpolator.push(makeState(1, 1000, 0), 1000));
    REQUIRE(interpolator.push(makeState(2, 1000, 10 * one), 1000));
    // The measured clock offset moves the target onto the newer sample.
    const auto sample = interpolator.sample(1000);
    REQUIRE(sample.has_value());
    CHECK_EQ(sample->pos.x, 10 * one);
    const auto later = interpolator.sample(5000);
    REQUIRE(later.has_value());
    CHECK_EQ(later->pos.x, 10 * one);
}

DFTEST_MAIN
