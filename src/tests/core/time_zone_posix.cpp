// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <span>
#include <catch2/catch_test_macros.hpp>

#include "core/hle/service/psc/time/errors.h"
#include "core/hle/service/psc/time/time_zone.h"

// TimeZone::ToPosixTime writes out_times[0] unconditionally. An output span that cannot
// hold a result must fail instead of being written past.

namespace {
Tz::Rule MinimalRule() {
    Tz::Rule rule{};
    rule.timecnt = 0;
    rule.typecnt = 1;
    rule.charcnt = 1;
    return rule;
}
} // namespace

TEST_CASE("PSC time ToPosixTime rejects an empty output span", "[core]") {
    Service::PSC::Time::TimeZone time_zone{};
    const auto rule{MinimalRule()};
    const Service::PSC::Time::CalendarTime calendar{2024, 6, 15, 12, 0, 0};

    u32 count{0xFFFFFFFF};
    std::span<s64> empty{};
    const auto result{time_zone.ToPosixTime(count, empty, 1, calendar, rule)};
    REQUIRE(result == Service::PSC::Time::ResultInvalidArgument);
    REQUIRE(count == 0xFFFFFFFF);
}

TEST_CASE("PSC time ToPosixTime fills a one-entry output span", "[core]") {
    Service::PSC::Time::TimeZone time_zone{};
    const auto rule{MinimalRule()};
    const Service::PSC::Time::CalendarTime calendar{2024, 6, 15, 12, 0, 0};

    std::array<s64, 1> out_times{0};
    u32 count{0};
    const auto result{time_zone.ToPosixTime(count, out_times, out_times.size(), calendar, rule)};
    REQUIRE(result.IsSuccess());
    REQUIRE(count == 1);
}
