// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

/// How BootGame waits for the game list scan before booting.
/// Direct launches wait for the whole scan because updates and DLC only reach the content
/// provider through it. Library selections keep their old visible-row behaviour, and a launch
/// that already made the decision passes None so it is not gated again.
enum class BootScanWait {
    None,
    VisibleRows,
    FullScan,
};

/// Whether this launch still has to wait for the scan. A launch that already decided (None) never
/// waits again, so the timeout path boots exactly once even when the scan never completes.
[[nodiscard]] constexpr bool WaitsForScan(BootScanWait scan_wait, bool populating,
                                          bool verifying_visible_rows) {
    switch (scan_wait) {
    case BootScanWait::FullScan:
        return populating;
    case BootScanWait::VisibleRows:
        return verifying_visible_rows;
    case BootScanWait::None:
    default:
        return false;
    }
}
