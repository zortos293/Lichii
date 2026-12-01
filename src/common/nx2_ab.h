// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <optional>
#include <string_view>

#include "common/common_types.h"

/// In-run A/B: EDEN_NX2_AB=<VARIABLE>=<value>[:<seconds>] switches one experiment switch between
/// its environment value (A) and <value> (B) by itself, every <seconds> (default 6), in the order
/// A B B A A B B A ... so a steady drift cancels. Each window's presents per second, counted
/// after its first second, go to the log as "Nx2 A/B window": one boot measures several pairs.
/// Each window also logs its "unpaced FPS": the rate without the time presents waited for their
/// vblank, so gains still show when the game sits at its frame cap (EDEN_NX2_UNPACED=1 logs the
/// windows without a switch). Only switches whose accessor asks Target() take part (and only ones safe to flip at any time).
namespace Common::Nx2Ab {

/// Presents counted for the windows (vi present path).
inline std::atomic<u64> g_presents{};

/// Time presents spent waiting for their vblank (the frame cap), for the unpaced FPS.
inline std::atomic<u64> g_pace_ns{};

/// Each present, with the time it waited for its vblank. Starts the windows when configured
/// (EDEN_NX2_AB, or EDEN_NX2_UNPACED=1 for windows without a switch).
void NotePresent(u64 pace_ns) noexcept;

/// B's value when `variable` is the A/B switch (and starts the window clock), else nullopt.
/// Accessors call it once (cache the result) and then ask InB() per use.
[[nodiscard]] std::optional<std::string_view> Target(std::string_view variable);

inline std::atomic<bool> g_b_window{};

/// Whether a B window is running now.
[[nodiscard]] inline bool InB() noexcept {
    return g_b_window.load(std::memory_order_relaxed);
}

} // namespace Common::Nx2Ab
