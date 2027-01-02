// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <chrono>
#include <optional>
#include <utility>

#include "common/common_types.h"

namespace VideoCommon {

/// Tells whether the game misses its frame times, from the time of each present. The time a frame
/// should take is the shortest one the game has kept up in this session: a game that limits itself
/// to 30 FPS is on time at 30, one that ran its menu at 60 is late at 40.
class FrameRoom {
public:
    using Clock = std::chrono::steady_clock;

    /// @return Whether the frame that ends now came late, or it isn't known yet what is on time.
    bool Late(Clock::time_point now) {
        const Clock::time_point previous = std::exchange(last, now);
        if (previous == Clock::time_point{} || now - previous > Loading) {
            steady = {};
            return false;
        }
        const Clock::duration frame = now - previous;
        ++steady.frames;
        steady.total += frame;
        steady.longest = std::max(steady.longest, frame);
        if (steady.longest > WithMargin(steady.total / steady.frames)) {
            steady = {.frames = 1, .total = frame, .longest = frame};
        } else if (steady.frames == SteadyFrames) {
            const auto mean = std::max<Clock::duration>(steady.total / SteadyFrames, Shortest);
            on_time = std::min(on_time.value_or(mean), mean);
            steady = {};
        }
        return !on_time || frame > WithMargin(*on_time);
    }

private:
    static constexpr u32 SteadyFrames = 30;
    /// No present for this long is a loading screen or a stall, not a slow scene.
    static constexpr std::chrono::milliseconds Loading{250};
    /// 120 FPS: a game without its speed limit isn't asked to keep that up.
    static constexpr std::chrono::microseconds Shortest{8333};

    static constexpr Clock::duration WithMargin(Clock::duration frame) {
        return frame * 5 / 4;
    }

    struct Steady {
        u32 frames{};
        Clock::duration total{};
        Clock::duration longest{};
    };

    Clock::time_point last{};
    Steady steady;
    std::optional<Clock::duration> on_time;
};

} // namespace VideoCommon
