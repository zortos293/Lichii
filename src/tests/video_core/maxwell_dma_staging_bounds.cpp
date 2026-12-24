// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "core/core.h"
#include "core/device_memory.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/kernel.h"
#include "core/memory.h"
#include "tests/core/system_test_context.h"
#include "video_core/engines/maxwell_dma.h"
#include "video_core/gpu.h"
#include "video_core/memory_manager.h"
#include "video_core/renderer_null/null_rasterizer.h"

namespace {

using Tegra::Engines::MaxwellDMA;

// gk104_copy (clb0b5) register word indices, matching MaxwellDMA::Regs.
constexpr u32 OFFSET_IN_UPPER = 0x400 / sizeof(u32);
constexpr u32 OFFSET_IN_LOWER = 0x404 / sizeof(u32);
constexpr u32 OFFSET_OUT_UPPER = 0x408 / sizeof(u32);
constexpr u32 OFFSET_OUT_LOWER = 0x40c / sizeof(u32);
constexpr u32 PITCH_IN = 0x410 / sizeof(u32);
constexpr u32 PITCH_OUT = 0x414 / sizeof(u32);
constexpr u32 LINE_LENGTH_IN = 0x418 / sizeof(u32);
constexpr u32 LINE_COUNT = 0x41c / sizeof(u32);
constexpr u32 LAUNCH_DMA = 0x300 / sizeof(u32);

// LaunchDMA bits.
constexpr u32 SRC_LAYOUT_PITCH = 1u << 7;
constexpr u32 DST_LAYOUT_PITCH = 1u << 8;
constexpr u32 MULTI_LINE = 1u << 9;

struct DmaFixture {
    ScopedSystemTestContext context;
    Core::System system;
    Core::DeviceMemory physical;
    Tegra::MaxwellDeviceMemoryManager device{physical};
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    std::optional<Tegra::MemoryManager> memory;
    std::unique_ptr<Kernel::KProcess> process;
    Core::Asid asid{};

    static constexpr GPUVAddr GpuBase = 0x100000;
    static constexpr u64 MapSize = 0x40000;

    DmaFixture() {
        system.Initialize();
        process = std::make_unique<Kernel::KProcess>(system.Kernel());
        auto& table = process->GetPageTable().GetImpl();
        table.Resize(24, 12);
        u8* bytes = physical.GetPointerFromRaw<u8>(0x10000);
        std::memset(bytes, 0, MapSize);
        for (u64 page = 0; page < MapSize / 0x1000; ++page) {
            table.entries.GetAndFault(0x10 + page)
                .Store(false, Common::PageType::Memory, 1,
                       reinterpret_cast<uintptr_t>(bytes) - 0x10000);
        }
        process->GetMemory().SetCurrentPageTable(*process);
        asid = device.RegisterProcess(&process->GetMemory());
        device.BindInterface(&rasterizer);
        device.Map(0x10000, 0x10000, MapSize, asid);
        memory.emplace(system, device, 32, 1ULL << 31, 16);
        memory->BindRasterizer(&rasterizer);
        memory->Map(GpuBase, 0x10000, MapSize, Tegra::PTEKind::PITCH, true);
    }
    ~DmaFixture() {
        memory.reset();
        device.Unmap(0x10000, MapSize);
        device.UnregisterProcess(asid);
        system.Kernel().UnregisterKernelObject(process.get());
    }

    void SetRegs(MaxwellDMA& dma, GPUVAddr src, GPUVAddr dst, u32 pitch_in, u32 pitch_out,
                 u32 line_length, u32 line_count) {
        dma.CallMethod(system, OFFSET_IN_UPPER, static_cast<u32>(src >> 32), false);
        dma.CallMethod(system, OFFSET_IN_LOWER, static_cast<u32>(src), false);
        dma.CallMethod(system, OFFSET_OUT_UPPER, static_cast<u32>(dst >> 32), false);
        dma.CallMethod(system, OFFSET_OUT_LOWER, static_cast<u32>(dst), false);
        dma.CallMethod(system, PITCH_IN, pitch_in, false);
        dma.CallMethod(system, PITCH_OUT, pitch_out, false);
        dma.CallMethod(system, LINE_LENGTH_IN, line_length, false);
        dma.CallMethod(system, LINE_COUNT, line_count, false);
    }

    void Launch(MaxwellDMA& dma, u32 launch_word) {
        dma.CallMethod(system, LAUNCH_DMA, launch_word, true);
    }

    std::vector<u8> ReadGpu(GPUVAddr addr, std::size_t size) {
        std::vector<u8> out(size);
        memory->ReadBlock(addr, out.data(), size);
        return out;
    }
};

} // namespace

TEST_CASE("MaxwellDMA discards block-linear copies whose staging exceeds 32 bits",
          "[video_core][maxwell_dma]") {
    DmaFixture f;
    MaxwellDMA dma{*f.memory};

    constexpr GPUVAddr src = DmaFixture::GpuBase;
    constexpr GPUVAddr dst = DmaFixture::GpuBase + 0x20000;

    // Sentinel pattern at the destination: a discarded copy must leave it alone.
    std::vector<u8> sentinel(0x100, 0xCD);
    f.memory->WriteBlock(dst, sentinel.data(), sentinel.size());

    // BL -> BL: intermediate = line_length_in * line_count = 4 GiB. Before the guard this
    // wrapped the staging buffer to 0 bytes and the copy loop walked out of bounds.
    f.SetRegs(dma, src, dst, 0x1000, 0x1000, 0x10000, 0x10000);
    f.Launch(dma, MULTI_LINE); // both layouts block-linear
    CHECK(f.ReadGpu(dst, sentinel.size()) == sentinel);

    // BL -> pitch: dst span = pitch_out * line_count = 4 GiB.
    f.SetRegs(dma, src, dst, 0x1000, 0x10000, 0x1000, 0x10000);
    f.Launch(dma, MULTI_LINE | DST_LAYOUT_PITCH);
    CHECK(f.ReadGpu(dst, sentinel.size()) == sentinel);

    // pitch -> BL: src span = pitch_in * line_count = 4 GiB.
    f.SetRegs(dma, src, dst, 0x10000, 0x1000, 0x1000, 0x10000);
    f.Launch(dma, MULTI_LINE | SRC_LAYOUT_PITCH);
    CHECK(f.ReadGpu(dst, sentinel.size()) == sentinel);
}

TEST_CASE("MaxwellDMA still executes an in-range pitch-to-pitch copy", "[video_core][maxwell_dma]") {
    DmaFixture f;
    MaxwellDMA dma{*f.memory};

    constexpr GPUVAddr src = DmaFixture::GpuBase;
    constexpr GPUVAddr dst = DmaFixture::GpuBase + 0x20000;

    std::vector<u8> pattern(0x40);
    for (std::size_t i = 0; i < pattern.size(); ++i) {
        pattern[i] = static_cast<u8>(0xA0 + i);
    }
    f.memory->WriteBlock(src, pattern.data(), pattern.size());

    f.SetRegs(dma, src, dst, 0x40, 0x40, 0x40, 1);
    f.Launch(dma, MULTI_LINE | SRC_LAYOUT_PITCH | DST_LAYOUT_PITCH);
    CHECK(f.ReadGpu(dst, pattern.size()) == pattern);
}
