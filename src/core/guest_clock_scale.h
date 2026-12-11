// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <limits>
#include "common/common_types.h"
#include "common/settings_enums.h"
#include "common/uint128.h"

namespace Core::Timing {

constexpr u32 CPU_CLOCK_BASE_MHZ = 1020;
constexpr u32 CPU_CLOCK_BOOST_MHZ = 1734;
constexpr u32 CPU_CLOCK_OVERCLOCK_MHZ = 2040;

constexpr u32 CpuClockTargetMhz(Settings::CpuClock clock) {
    switch (clock) {
    case Settings::CpuClock::Boost:
        return CPU_CLOCK_BOOST_MHZ;
    case Settings::CpuClock::Overclock:
        return CPU_CLOCK_OVERCLOCK_MHZ;
    default:
        return CPU_CLOCK_BASE_MHZ;
    }
}

/// Scales raw counter ticks into the time base exposed to the guest
/// (CNTPCT / svcGetSystemTick): fast_cpu_time clocks run the guest counter
/// faster than real time, and core-speed sync ties it to the speed limit.
[[nodiscard]] inline u64 ScaleTicksToGuest(u64 ticks, Settings::CpuClock clock,
                                           bool sync_core_speed, f64 speed_limit) {
    if (const u32 target = CpuClockTargetMhz(clock); target != CPU_CLOCK_BASE_MHZ) {
        ticks = ticks * target / CPU_CLOCK_BASE_MHZ;
    }
    // A zero speed limit (the setting's range starts at 0) cannot scale:
    // dividing by it is not a counter. Both scale functions skip sync scaling
    // for it alike, so the counter and the timeouts stay in one time base.
    if (sync_core_speed && speed_limit > 0.0) {
        ticks = static_cast<u64>(f64(ticks) / speed_limit);
    }
    return ticks;
}

/// Inverse of ScaleTicksToGuest for guest-supplied nanosecond timeouts.
///
/// On hardware, CNTPCT and the kernel's sleeps share one oscillator, so a
/// timeout the guest computes from its own counter lines up with the counter.
/// When the guest counter is scaled (fast_cpu_time, core-speed sync), an
/// unscaled timeout silently lives in a different time base than the counter;
/// converting here keeps svcSleepThread / WaitSynchronization / arbiter /
/// condvar / IPC timeouts in the same base the guest observes.
[[nodiscard]] inline s64 ScaleTimeoutNsFromGuest(s64 timeout_ns, Settings::CpuClock clock,
                                                 bool sync_core_speed, f64 speed_limit) {
    constexpr u64 kMax = static_cast<u64>((std::numeric_limits<s64>::max)());
    u64 scaled = static_cast<u64>(timeout_ns);
    if (const u32 target = CpuClockTargetMhz(clock); target != CPU_CLOCK_BASE_MHZ) {
        scaled = Common::MultiplyAndDivide64(scaled, CPU_CLOCK_BASE_MHZ, target);
    }
    if (sync_core_speed && speed_limit > 0.0) {
        // Clamp in the floating-point domain: converting a product outside
        // u64's range would be UB before any integer clamp could run.
        const f64 product = f64(scaled) * speed_limit;
        scaled = product >= f64(kMax) ? kMax : static_cast<u64>(product);
    }
    return static_cast<s64>(scaled > kMax ? kMax : scaled);
}

/// Absolute deadline tick + scaled timeout + adjust, saturated at s64 max.
/// The scaled timeout can be s64 max after ScaleTimeoutNsFromGuest clamps, so
/// a plain signed addition would overflow; a wrapped-negative deadline reads
/// as "no timeout" to the kernel's timer registration.
[[nodiscard]] inline s64 SaturatingAddDeadline(s64 tick, s64 scaled_ns, s64 adjust) {
    constexpr s64 kMax = (std::numeric_limits<s64>::max)();
    if (adjust > 0 && scaled_ns > kMax - adjust) {
        return kMax;
    }
    const s64 partial = scaled_ns + adjust;
    if (partial > 0 && tick > kMax - partial) {
        return kMax;
    }
    return tick + partial;
}

} // namespace Core::Timing
