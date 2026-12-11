// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "core/guest_clock_scale.h"

namespace {

using Core::Timing::SaturatingAddDeadline;
using Core::Timing::ScaleTicksToGuest;
using Core::Timing::ScaleTimeoutNsFromGuest;
using Settings::CpuClock;

// CNTPCT runs at CNTFRQ (19.2 MHz) on Switch; the wall clock converts
// nanoseconds with this ratio (Common::WallClock::NsToCNTPCTRatio).
constexpr u64 CNTFRQ = 19'200'000;

u64 NsToCntpctTicks(u64 ns) {
    return ns * CNTFRQ / 1'000'000'000;
}

// Guest-observed elapsed nanoseconds after the host has slept host_ns: the
// counter advances in its scaled time base.
f64 GuestObservedNs(u64 host_ns, CpuClock clock, bool sync, f64 speed_limit) {
    return f64(ScaleTicksToGuest(NsToCntpctTicks(host_ns), clock, sync, speed_limit)) * 1e9 /
           f64(CNTFRQ);
}

} // namespace

TEST_CASE("ScaleTicksToGuest: Normal is identity", "[core][timing]") {
    CHECK(ScaleTicksToGuest(0, CpuClock::Normal, false, 1.0) == 0);
    CHECK(ScaleTicksToGuest(123456789, CpuClock::Normal, false, 1.0) == 123456789);
}

TEST_CASE("ScaleTicksToGuest: Boost and Overclock ratios", "[core][timing]") {
    const u64 ticks = 1734 * 1020;
    CHECK(ScaleTicksToGuest(ticks, CpuClock::Boost, false, 1.0) == ticks * 1734 / 1020);
    CHECK(ScaleTicksToGuest(ticks, CpuClock::Overclock, false, 1.0) == ticks * 2040 / 1020);
}

TEST_CASE("ScaleTimeoutNsFromGuest: Normal is identity", "[core][timing]") {
    for (const s64 ns : {s64(1), s64(1000), s64(16'666'666), s64(1'000'000'000)}) {
        CHECK(ScaleTimeoutNsFromGuest(ns, CpuClock::Normal, false, 1.0) == ns);
    }
}

TEST_CASE("ScaleTimeoutNsFromGuest: Boost scales by base/target", "[core][timing]") {
    // Overclock is an exact 2x ratio.
    CHECK(ScaleTimeoutNsFromGuest(1'000'000'000, CpuClock::Overclock, false, 1.0) == 500'000'000);
    // Boost rounds down; error is below one part in 10^9.
    const s64 scaled = ScaleTimeoutNsFromGuest(1'000'000'000, CpuClock::Boost, false, 1.0);
    CHECK(scaled == s64(1'000'000'000.0 * 1020.0 / 1734.0));
}

TEST_CASE("ScaleTimeoutNsFromGuest: huge timeouts clamp without overflow", "[core][timing]") {
    const s64 max = (std::numeric_limits<s64>::max)();
    CHECK(ScaleTimeoutNsFromGuest(max, CpuClock::Normal, false, 1.0) == max);
    CHECK(ScaleTimeoutNsFromGuest(max, CpuClock::Boost, false, 1.0) > 0);
    CHECK(ScaleTimeoutNsFromGuest(max, CpuClock::Boost, false, 1.0) <= max);
    // sync at the 500% limit scales a huge value up; must clamp, not wrap.
    CHECK(ScaleTimeoutNsFromGuest(max / 2, CpuClock::Boost, true, 5.0) == max);
}

TEST_CASE("ScaleTimeoutNsFromGuest: float product past u64 clamps without UB", "[core][timing]") {
    const s64 max = (std::numeric_limits<s64>::max)();
    // Normal clock leaves the value unscaled, so sync at 500% pushes the f64
    // product past u64's range: the clamp must run before the conversion.
    CHECK(ScaleTimeoutNsFromGuest(max / 2, CpuClock::Normal, true, 5.0) == max);
    CHECK(ScaleTimeoutNsFromGuest(max, CpuClock::Normal, true, 5.0) == max);
    CHECK(ScaleTimeoutNsFromGuest(max, CpuClock::Overclock, true, 5.0) == max);
    // A product inside u64's range still scales normally.
    CHECK(ScaleTimeoutNsFromGuest(1'000'000'000, CpuClock::Normal, true, 2.0) ==
          2'000'000'000);
}

TEST_CASE("Zero speed limit cannot scale either path", "[core][timing]") {
    // The speed_limit setting's range starts at 0; with sync on, both the
    // counter and the timeout scaling must skip it alike, or waits and the
    // counter land in different time bases (and the counter's division by
    // zero is not a number at all).
    CHECK(ScaleTicksToGuest(1000, CpuClock::Normal, true, 0.0) == 1000);
    CHECK(ScaleTimeoutNsFromGuest(1'000'000, CpuClock::Normal, true, 0.0) == 1'000'000);
    CHECK(ScaleTimeoutNsFromGuest(16'000'000, CpuClock::Overclock, true, 0.0) ==
          ScaleTimeoutNsFromGuest(16'000'000, CpuClock::Overclock, false, 0.0));
}

TEST_CASE("SaturatingAddDeadline clamps instead of wrapping negative", "[core][timing]") {
    const s64 max = (std::numeric_limits<s64>::max)();
    CHECK(SaturatingAddDeadline(100, 200, 2) == 302);
    CHECK(SaturatingAddDeadline(0, max, 2) == max);
    CHECK(SaturatingAddDeadline(max - 1, 5, 2) == max);
    CHECK(SaturatingAddDeadline(max, max, 2) == max);
}

TEST_CASE("Sleep and counter share a time base", "[core][timing]") {
    const auto clock = GENERATE(CpuClock::Normal, CpuClock::Boost, CpuClock::Overclock);
    const auto sync = GENERATE(false, true);
    const f64 speed_limit = sync ? 1.5 : 1.0;

    for (const s64 guest_ns : {s64(1'000'000), s64(16'666'666), s64(250'000'000)}) {
        // The svc conversion (SleepThread / WaitSynchronization / arbiter /
        // condvar / IPC) maps the guest's requested timeout to host ns.
        const s64 host_ns = ScaleTimeoutNsFromGuest(guest_ns, clock, sync, speed_limit);
        REQUIRE(host_ns > 0);

        // The guest observes the counter advance over that host sleep.
        const f64 observed = GuestObservedNs(u64(host_ns), clock, sync, speed_limit);

        // On hardware (and under Normal) the ratio is 1. With the scaling
        // inverse applied it must stay 1 under every clock; before this
        // conversion the ratio was the clock ratio itself (1.7x under Boost).
        const f64 ratio = observed / f64(guest_ns);
        CAPTURE(int(clock), sync, guest_ns, host_ns, ratio);
        CHECK(ratio > 0.999);
        CHECK(ratio < 1.001);
    }
}
