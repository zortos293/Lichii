// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/hle/result.h"
#include "core/hle/service/set/system_settings_server.h"
#include "tests/core/system_test_context.h"

namespace {

// A non-null isolated data pointer keeps SetSaveNeeded() away from the
// filesystem; the pointer is never dereferenced.
std::shared_ptr<const Service::SystemDataView> FakeIsolatedData() {
    return {reinterpret_cast<const Service::SystemDataView*>(static_cast<uintptr_t>(0x10)),
            [](const Service::SystemDataView*) {}};
}

} // namespace

TEST_CASE("SetEulaVersions rejects more entries than the fixed array", "[core][set]") {
    ScopedSystemTestContext environment;
    Core::System system;
    Service::Set::ISystemSettingsServer server{system, FakeIsolatedData()};

    // The constructor seeds one EULA entry.
    std::array<Service::Set::EulaVersion, 32> out{};
    s32 count = 0;
    REQUIRE(server.GetEulaVersions(&count, std::span<Service::Set::EulaVersion>(out)).IsSuccess());
    REQUIRE(count == 1);
    const u32 seeded_version = out[0].version;

    // 33 entries is one past the fixed 32-slot array: the request must be
    // rejected and the stored settings left untouched.
    std::vector<Service::Set::EulaVersion> entries(33);
    CHECK(server.SetEulaVersions(std::span<Service::Set::EulaVersion>(entries)) == ResultUnknown);

    count = 0;
    REQUIRE(server.GetEulaVersions(&count, std::span<Service::Set::EulaVersion>(out)).IsSuccess());
    CHECK(count == 1);
    CHECK(out[0].version == seeded_version);

    // A request within capacity is accepted and round-trips.
    entries.resize(2);
    entries[0].version = 0xAABBCCDD;
    entries[1].version = 0x11223344;
    CHECK(server.SetEulaVersions(std::span<Service::Set::EulaVersion>(entries)).IsSuccess());

    count = 0;
    REQUIRE(server.GetEulaVersions(&count, std::span<Service::Set::EulaVersion>(out)).IsSuccess());
    CHECK(count == 2);
    CHECK(out[0].version == 0xAABBCCDD);
    CHECK(out[1].version == 0x11223344);
}
