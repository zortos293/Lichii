// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "lichii/boot_scan_wait.h"

TEST_CASE("Direct launches wait for the whole scan", "[lichii][boot_scan]") {
    // A game launched by path needs the scan for its update and DLC to reach the provider.
    CHECK(WaitsForScan(BootScanWait::FullScan, true, false));
    CHECK(WaitsForScan(BootScanWait::FullScan, true, true));
    // Nothing to wait for once the scan finished.
    CHECK_FALSE(WaitsForScan(BootScanWait::FullScan, false, false));
    CHECK_FALSE(WaitsForScan(BootScanWait::FullScan, false, true));
}

TEST_CASE("Library selections keep their visible-row wait", "[lichii][boot_scan]") {
    CHECK_FALSE(WaitsForScan(BootScanWait::VisibleRows, true, false));
    CHECK(WaitsForScan(BootScanWait::VisibleRows, false, true));
    CHECK(WaitsForScan(BootScanWait::VisibleRows, true, true));
}

TEST_CASE("A launch that already decided never waits again", "[lichii][boot_scan]") {
    // The completion and timeout paths re-enter BootGame with None. If that were still gated, a
    // scan that never completes would re-arm the timer forever and the boot would never happen.
    for (const bool populating : {true, false}) {
        for (const bool verifying : {true, false}) {
            CHECK_FALSE(WaitsForScan(BootScanWait::None, populating, verifying));
        }
    }
}
