// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "recompiler/program.h"
#include "recompiler/usage.h"

using namespace Recompiler;

namespace {

ProgramUsage UsageOf(const std::vector<u32>& code, std::vector<u32> entries) {
    Module module{};
    module.image = {reinterpret_cast<const u8*>(code.data()), code.size() * 4};
    module.text_end = static_cast<u32>(code.size() * 4);
    module.functions = entries;
    module.entries = std::move(entries);
    return FindUsage(module, FindFunctions(module));
}

} // Anonymous namespace

TEST_CASE("Registers stay in use across a call that finds a thread variable", "[recompiler]") {
    const auto usage = UsageOf(
        {
            0xAA0003E9, // mov x9, x0
            0xD63F0020, // blr x1
            0xD63F0020, // blr x1
            0x8B020120, // add x0, x9, x2
            0xD65F03C0, // ret
        },
        {0});
    CHECK(usage.functions.at(0).reads[2]);
    CHECK(usage.after_call.at(4)[9]);
}

TEST_CASE("A function that keeps every register gives them all back", "[recompiler]") {
    const auto usage = UsageOf(
        {
            0xF81F0FE9, // str x9, [sp, #-16]!
            0xF9400409, // ldr x9, [x0, #8]
            0xF9400120, // ldr x0, [x9]
            0xF84107E9, // ldr x9, [sp], #16
            0xD65F03C0, // ret
        },
        {0});
    CHECK(usage.functions.at(0).returns[9]);
}

TEST_CASE("A function that changes the stack goes on with the other one's registers", "[recompiler]") {
    const auto usage = UsageOf(
        {
            0x94000002, // bl 8
            0xD65F03C0, // ret
            0xA9404C12, // ldp x18, x19, [x0]
            0xF9400809, // ldr x9, [x0, #16]
            0x9100013F, // mov sp, x9
            0xD65F03C0, // ret
        },
        {0});
    CHECK(usage.functions.at(8).returns[9]);
}

TEST_CASE("A jump to a place the function put in a register stays inside it", "[recompiler]") {
    const std::vector<u32> code{
        0x10000067, // adr x7, 12
        0xD61F00E0, // br x7
        0xD4200000, // brk #0
        0xD65F03C0, // ret
    };
    Module module{};
    module.image = {reinterpret_cast<const u8*>(code.data()), code.size() * 4};
    module.text_end = static_cast<u32>(code.size() * 4);
    module.functions = module.entries = {0};
    const Program program = FindFunctions(module);
    REQUIRE(program.functions.size() == 1);
    CHECK(program.functions[0].open_jumps == 0);
    CHECK(program.functions[0].jump_tables.at(4) == std::vector<u32>{12});
}
