// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <memory>
#include <thread>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "recompiler/compiler.h"
#include "recompiler/image.h"
#include "recompiler/program.h"
#include "recompiler/usage.h"

using namespace Recompiler;

namespace {

constexpr u64 Base = 0x10000000;

std::unique_ptr<Image> Build(const std::vector<u32>& code) {
    Module module{};
    module.name = "test";
    module.image = {reinterpret_cast<const u8*>(code.data()), code.size() * 4};
    module.text_end = static_cast<u32>(code.size() * 4);
    module.entries = module.functions = {0};
    const Program program = FindFunctions(module);
    std::vector<const Function*> functions;
    for (const Function& function : program.functions) {
        functions.push_back(&function);
    }
    const CompileResult result = Compile(module, program, FindUsage(module, program), functions);
    REQUIRE(result.error.empty());
    const std::span<const u8> object{result.object};
    auto image = std::make_unique<Image>(std::span{&object, 1}, Base);
    REQUIRE(image->Error().empty());
    return image;
}

} // Anonymous namespace

TEST_CASE("A loop that waits for another thread sees what it writes", "[recompiler]") {
    const auto image = Build({
        0xB9400001, // ldr w1, [x0]
        0x34FFFFE1, // cbz w1, -4
        0xD65F03C0, // ret
    });
    alignas(8) u32 word{};
    GuestState state{};
    Code none = nullptr;
    state.code = &none;
    state.x[0] = reinterpret_cast<u64>(&word);
    state.x[30] = Base + 0x1000;
    std::atomic<bool> done{};
    std::thread guest{[&] {
        image->Find(0)(&state, 0);
        done = true;
    }};
    std::this_thread::sleep_for(std::chrono::milliseconds{50});
    CHECK(!done);
    std::atomic_ref{word}.store(1);
    for (int i = 0; i < 100 && !done; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{10});
    }
    CHECK(done);
    std::atomic_ref{state.halt}.store(1); // Ends the loop that saw nothing
    guest.join();
}
