// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <span>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "common/input.h"
#include "input_common/drivers/virtual_amiibo.h"

namespace {

void MakeWaitingAmiibo(InputCommon::VirtualAmiibo& amiibo) {
    const PadIdentifier id{};
    amiibo.PreSetController(id);
    REQUIRE(amiibo.SetPollingMode(id, Common::Input::PollingMode::NFC) ==
            Common::Input::DriverResult::Success);
    REQUIRE(amiibo.StartNfcPolling(id) == Common::Input::NfcState::Success);
}

} // namespace

TEST_CASE("VirtualAmiibo: a signature-bearing dump fits the tag buffer", "[input_common]") {
    // Regression test: dumps with a trailing signature are 0x23C bytes long,
    // while the emulated tag buffer is 0x21C bytes. Loading such a dump must
    // not write past the buffer; the signature tail is dropped.
    InputCommon::VirtualAmiibo amiibo{"virtual_amiibo"};
    MakeWaitingAmiibo(amiibo);
    std::vector<u8> data(0x23C, 0xAA);
    REQUIRE(amiibo.LoadAmiibo(std::span<u8>(data)) == InputCommon::VirtualAmiibo::Info::Success);

    const PadIdentifier id{};
    std::vector<u8> out;
    REQUIRE(amiibo.ReadAmiiboData(id, out) == Common::Input::NfcState::Success);
    REQUIRE(out.size() == 0x21C);
    REQUIRE(out == std::vector<u8>(0x21C, 0xAA));
}

TEST_CASE("VirtualAmiibo: ordinary and mifare dumps still load", "[input_common]") {
    {
        InputCommon::VirtualAmiibo amiibo{"virtual_amiibo"};
        MakeWaitingAmiibo(amiibo);
        std::vector<u8> data(0x21C, 0xBB);
        REQUIRE(amiibo.LoadAmiibo(std::span<u8>(data)) == InputCommon::VirtualAmiibo::Info::Success);
    }
    {
        InputCommon::VirtualAmiibo amiibo{"virtual_amiibo"};
        MakeWaitingAmiibo(amiibo);
        std::vector<u8> data(0x400, 0xCC);
        REQUIRE(amiibo.LoadAmiibo(std::span<u8>(data)) == InputCommon::VirtualAmiibo::Info::Success);
    }
    {
        InputCommon::VirtualAmiibo amiibo{"virtual_amiibo"};
        MakeWaitingAmiibo(amiibo);
        std::vector<u8> data(0x100, 0xDD);
        REQUIRE(amiibo.LoadAmiibo(std::span<u8>(data)) ==
                InputCommon::VirtualAmiibo::Info::NotAnAmiibo);
    }
}
