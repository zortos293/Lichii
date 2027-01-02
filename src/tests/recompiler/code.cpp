// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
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

std::unique_ptr<Image> Build(const std::vector<u32>& code, std::vector<u32> starts = {0}) {
    Module module{};
    module.name = "test";
    module.image = {reinterpret_cast<const u8*>(code.data()), code.size() * 4};
    module.text_end = static_cast<u32>(code.size() * 4);
    module.entries = module.functions = std::move(starts);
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

TEST_CASE("Functions with a check take the place of others and ask for watched pages", "[recompiler]") {
    const std::vector<u32> code{
        0xF9400002, // 0: ldr x2, [x0]
        0xF9000022, // str x2, [x1]
        0xD65F03C0, // ret
        0xA9BF7BFD, // c: stp x29, x30, [sp, -16]!
        0x97FFFFFC, // bl 0
        0xA8C17BFD, // ldp x29, x30, [sp], 16
        0xD65F03C0, // ret
    };
    Module module{};
    module.name = "test";
    module.image = {reinterpret_cast<const u8*>(code.data()), code.size() * 4};
    module.text_end = static_cast<u32>(code.size() * 4);
    module.entries = module.functions = {0, 0xC};
    const auto image = Build(code, {0, 0xC});
    const CompileResult result = CompileChecked(module, std::vector<u32>{0, 0xC}, std::vector<u32>{0xC});
    REQUIRE(result.error.empty());
    const std::span<const u8> object{result.object};
    const Image checked{std::span{&object, 1}, Base, {}, image.get()};
    REQUIRE(checked.Error().empty());

    static u32 reads;
    static u32 writes;
    reads = writes = 0;
    static constexpr WatchedMemory Watched{
        [](GuestState*, u64 address, u32 size, void* to) __attribute__((sysv_abi)) {
            ++reads;
            std::memcpy(to, reinterpret_cast<const void*>(address), size);
        },
        [](GuestState*, u64 address, u32 size, const void* from) __attribute__((sysv_abi)) {
            ++writes;
            std::memcpy(reinterpret_cast<void*>(address), from, size);
        },
        [](GuestState*, u64) __attribute__((sysv_abi)) {},
    };
    alignas(16) std::array<u64, 2> stack{};
    alignas(4096) static std::array<std::array<u64, 512>, 2> memory;
    std::array<u64, 2> pages{7, 7};
    GuestState state{};
    Code none = nullptr;
    state.code = &none;
    state.pages = pages.data();
    state.page_mask = 1;
    state.watched = &Watched;
    const auto run = [&](u64 value) {
        memory[0][0] = value;
        state.x[0] = reinterpret_cast<u64>(&memory[0]);
        state.x[1] = reinterpret_cast<u64>(&memory[1]);
        state.x[30] = Base + 0x1000;
        state.x[31] = reinterpret_cast<u64>(stack.data() + stack.size());
        image->Find(0xC)(&state, 0);
        CHECK(memory[1][0] == value);
        CHECK(state.pc == Base + 0x1000);
    };
    run(1);
    CHECK(reads + writes == 0);
    REQUIRE(image->Replace(0xC, checked.Find(0xC)));
    run(2);
    CHECK(reads == 2);
    CHECK(writes == 2);
    pages = {2, 2};
    run(3);
    CHECK(reads == 2);
    CHECK(writes == 2);
}
