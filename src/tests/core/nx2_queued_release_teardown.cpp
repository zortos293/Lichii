// SPDX-FileCopyrightText: Copyright 2026 Lichii contributors
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <functional>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>
#include <catch2/generators/catch_generators.hpp>

#include "common/literals.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "core/frontend/emu_window.h"
#include "core/frontend/graphics_context.h"
#include "core/hle/kernel/k_process.h"
#include "core/hle/kernel/k_thread.h"
#include "core/hle/service/nvdrv/devices/nx2_stub_device.h"
#include "core/hle/service/nvdrv/nvdrv.h"
#include "tests/core/switch2_metadata.h"
#include "tests/core/system_test_context.h"
#include "tests/video_core/null_rasterizer.h"
#include "video_core/gpu.h"
#include "video_core/host1x/host1x.h"
#include "video_core/renderer_base.h"

namespace {

class TeardownWindow final : public Core::Frontend::EmuWindow {
public:
    std::unique_ptr<Core::Frontend::GraphicsContext> CreateSharedContext() const override {
        return std::make_unique<Core::Frontend::GraphicsContext>();
    }
    bool IsShown() const override {
        return false;
    }
};

/// Counts the unmaps that reach it. The test owns it, so one that comes after the renderer is
/// gone is counted too instead of reading freed memory.
class UnmapCounter : public NullRasterizer {
public:
    void InvalidateRegion(DAddr, u64, VideoCommon::CacheType) override {
        ++(renderer_alive ? while_alive : after_renderer);
    }

    bool renderer_alive{true};
    int while_alive{};
    int after_renderer{};
};

/// Records what the caches are told, and holds back operations that wait for the host GPU.
class CacheRecorder final : public UnmapCounter {
public:
    enum class Kind { Flush, Drop, DropBuffers, Unmap, Invalidate, Remap };
    struct Event {
        Kind kind;
        u64 address; ///< Device address; GPU address for Remap
        u64 size;
        bool mapped; ///< Whether the device address had memory then

        bool operator==(const Event&) const = default;
    };

    void FlushRegion(DAddr address, u64 size, VideoCommon::CacheType) override {
        Add(Kind::Flush, address, size);
    }
    void InvalidateRegion(DAddr address, u64 size, VideoCommon::CacheType type) override {
        UnmapCounter::InvalidateRegion(address, size, type);
        Add(Kind::Invalidate, address, size);
    }
    void UnmapMemory(DAddr address, u64 size) override {
        Add(Kind::Unmap, address, size);
    }
    bool DropMemory(DAddr address, u64 size, VideoCommon::CacheType which) override {
        if (which == VideoCommon::CacheType::All &&
            std::ranges::find(reached_into, address) != reached_into.end()) {
            ++refused;
            return false;
        }
        Add(which == VideoCommon::CacheType::All ? Kind::Drop : Kind::DropBuffers, address, size);
        std::erase_if(stream_pages, [&](DAddr page) {
            const bool dropped = page >= address && page - address < size;
            if (dropped) {
                smmu->UpdatePagesCachedCount(page, 0x1000, -1);
            }
            return dropped;
        });
        return true;
    }
    void ModifyGPUMemory(size_t, GPUVAddr address, u64 size) override {
        Add(Kind::Remap, address, size);
    }
    void SyncOperation(std::function<void()>&& func) override {
        if (hold_operations) {
            operations.push_back(std::move(func));
        } else {
            func();
        }
    }

    /// The host GPU got here: runs what was held back, in order.
    void HostGpuDone() {
        for (auto& operation : std::exchange(operations, {})) {
            operation();
        }
    }
    size_t Count(Kind kind) const {
        return static_cast<size_t>(std::ranges::count(events, kind, &Event::kind));
    }

    /// A stream that runs past the range before counts a device page, until it is dropped.
    void StreamPage(DAddr page) {
        smmu->UpdatePagesCachedCount(page, 0x1000, 1);
        stream_pages.push_back(page);
    }

    // Read and changed while the GPU thread is idle.
    Tegra::MaxwellDeviceMemoryManager* smmu{};
    std::vector<Event> events;
    bool hold_operations{};
    std::vector<std::function<void()>> operations;
    std::vector<DAddr> stream_pages;
    std::vector<DAddr> reached_into; ///< Device ranges an image of other memory reaches into
    int refused{};

private:
    void Add(Kind kind, u64 address, u64 size) {
        if (smmu != nullptr) {
            events.push_back({kind, address, size,
                              kind != Kind::Remap && smmu->GetPointer<u8>(address) != nullptr});
        }
    }
};

class CountingRenderer final : public VideoCore::RendererBase {
public:
    CountingRenderer(Core::Frontend::EmuWindow& window, UnmapCounter& rasterizer_)
        : RendererBase{window, window.CreateSharedContext()}, rasterizer{rasterizer_} {}
    ~CountingRenderer() override {
        rasterizer.renderer_alive = false;
    }

    void Composite(std::span<const Tegra::FramebufferConfig>) override {}
    std::vector<u8> GetAppletCaptureBuffer() override {
        return {};
    }
    VideoCore::RasterizerInterface* ReadRasterizer() override {
        return &rasterizer;
    }
    [[nodiscard]] std::string GetDeviceVendor() const override {
        return "Test";
    }

private:
    UnmapCounter& rasterizer;
};

} // namespace

// The GPU thread is the first to stop when a game closes, and services queue work until they
// close. A queued Switch 2 memory release then owns the closed session's heap mapping alone.
TEST_CASE("A Switch 2 memory release nobody ran unmaps before the renderer is destroyed",
          "[core][nvdrv][nx2_queued_release]") {
    using namespace Common::Literals;
    using namespace Service::Nvidia;
    using Devices::Nx2GpuMemoryRegistry;
    ScopedSystemTestContext environment;
    const auto backend = Settings::values.renderer_backend.GetValue();
    SCOPE_EXIT { Settings::values.renderer_backend.SetValue(backend); };
    Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);

    TeardownWindow window;
    UnmapCounter unmaps;
    Core::System system;
    REQUIRE(system.Initialize());
    auto& kernel = system.Kernel();
    Kernel::KThread bootstrap{kernel};
    REQUIRE(Kernel::KThread::InitializeDummyThread(system, &bootstrap, nullptr).IsSuccess());
    kernel.SetCurrentEmuThread(&bootstrap);
    REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
    bool closed = false;
    const auto close_game = [&] {
        if (!closed) {
            closed = true;
            system.ShutdownMainProcess();
            kernel.SetCurrentEmuThread(nullptr);
            kernel.UnregisterKernelObject(&bootstrap);
        }
    };
    SCOPE_EXIT { close_game(); };
    system.GPU().BindRenderer(std::make_unique<CountingRenderer>(window, unmaps));

    // Without Start the commands stay queued as they do for a game closed while it loads.
    SECTION("closed while loading") {}
    SECTION("closed while running") {
        system.GPU().Start();
        system.GPU().NotifyShutdown();
    }

    // The driver maps a heap this big through one area, which the session and queued work own.
    constexpr u64 heap_size = 32_MiB;
    constexpr u64 mapped_size = 0x4000;
    auto* const process = Kernel::KProcess::Create(kernel);
    REQUIRE(process);
    REQUIRE(process->LoadFromMetadata(kernel, Switch2Metadata(), 0x1000, {}, 0).IsSuccess());
    Kernel::KProcess::Register(kernel, process);
    Kernel::KProcessAddress heap_start{};
    REQUIRE(process->GetPageTable().SetMaxHeapSize(heap_size).IsSuccess());
    REQUIRE(process->GetPageTable().SetHeapSize(&heap_start, heap_size).IsSuccess());
    const u64 heap = GetInteger(heap_start);

    auto module = std::make_unique<Module>(system);
    Devices::g_nx2_driver = true;
    auto& registry = Nx2GpuMemoryRegistry::Get();
    SCOPE_EXIT {
        module.reset();
        Devices::g_nx2_driver = false;
        registry.Reset();
    };
    auto& container = module->GetContainer();
    const auto session = container.OpenSession(process);
    REQUIRE(container.GetSession(session)->has_preallocated_area);
    const DeviceFD fd = module->Open("/dev/nvhost-as-gpu", session);
    Ioctl alloc_as_ex{};
    alloc_as_ex.group.Assign('A');
    alloc_as_ex.cmd.Assign(9);
    std::array<u8, 40> params{};
    REQUIRE(module->Ioctl1(fd, alloc_as_ex, params, params) == NvResult::Success);

    registry.Register(heap, mapped_size);
    REQUIRE(registry.DeviceAddressOf(heap));
    registry.Unmap(heap, mapped_size);
    registry.ReleaseBacking(heap, mapped_size);

    container.CloseSession(session);
    module.reset();
    process->Close(kernel);
    REQUIRE(unmaps.while_alive == 0);

    close_game();
    CHECK(unmaps.while_alive == 1);
    CHECK(unmaps.after_renderer == 0);
}

namespace {

using namespace Common::Literals;
using Service::Nvidia::Devices::Nx2DeviceSpace;
using Service::Nvidia::Devices::Nx2GpuMemoryRegistry;

/// A Switch 2 process with GPU address spaces, whose caches are recorded.
struct TileSystem {
    static constexpr u64 PoolSize = 2_MiB;
    static constexpr u64 Region = 0x8100000000;
    static constexpr u64 OtherRegion = 0x8200000000;

    explicit TileSystem(int address_spaces, u64 idle_limit) {
        using namespace Service::Nvidia;
        Settings::values.renderer_backend.SetValue(Settings::RendererBackend::Null);
        Devices::g_nx2_idle_tile_limit = idle_limit;
        REQUIRE(system.Initialize());
        auto& kernel = system.Kernel();
        bootstrap.emplace(kernel);
        REQUIRE(Kernel::KThread::InitializeDummyThread(system, &*bootstrap, nullptr).IsSuccess());
        kernel.SetCurrentEmuThread(&*bootstrap);
        REQUIRE(system.InitializeForGpuReplay(window, 0) == Core::SystemResultStatus::Success);
        auto& gpu = system.GPU();
        gpu.BindRenderer(std::make_unique<CountingRenderer>(window, caches));

        // Too small a heap for the driver to map through one area.
        process = Kernel::KProcess::Create(kernel);
        REQUIRE(process);
        REQUIRE(process->LoadFromMetadata(kernel, Switch2Metadata(), 0x1000, {}, 0).IsSuccess());
        Kernel::KProcess::Register(kernel, process);
        Kernel::KProcessAddress heap_start{};
        REQUIRE(process->GetPageTable().SetMaxHeapSize(2 * PoolSize).IsSuccess());
        REQUIRE(process->GetPageTable().SetHeapSize(&heap_start, 2 * PoolSize).IsSuccess());
        backing = GetInteger(heap_start);
        pool = backing + PoolSize;

        module = std::make_unique<Module>(system);
        Devices::g_nx2_driver = true;
        session = module->GetContainer().OpenSession(process);
        REQUIRE_FALSE(module->GetContainer().GetSession(session)->has_preallocated_area);
        for (int i = 0; i < address_spaces; ++i) {
            files.push_back(module->Open("/dev/nvhost-as-gpu", session));
            Ioctl alloc_as_ex{};
            alloc_as_ex.group.Assign('A');
            alloc_as_ex.cmd.Assign(9);
            std::array<u8, 40> params{};
            REQUIRE(module->Ioctl1(files.back(), alloc_as_ex, params, params) == NvResult::Success);
        }
        gpu.Start();
        caches.smmu = &Smmu();
        registry.Register(pool, PoolSize);
        registry.MapAt(Region, backing, PoolSize);
        Wait();
        pool_device = registry.DeviceAddressOf(pool).value();
        caches.events.clear();
    }

    ~TileSystem() {
        using namespace Service::Nvidia;
        if (module) {
            module->GetContainer().CloseSession(session);
        }
        system.GPU().NotifyShutdown();
        caches.smmu = nullptr;
        module.reset();
        Devices::g_nx2_driver = false;
        Devices::g_nx2_idle_tile_limit = Devices::Nx2IdleTileLimit;
        registry.Reset();
        process->Close(system.Kernel());
        system.ShutdownMainProcess();
        system.Kernel().SetCurrentEmuThread(nullptr);
        system.Kernel().UnregisterKernelObject(&*bootstrap);
        Settings::values.renderer_backend.SetValue(backend);
    }

    Tegra::MaxwellDeviceMemoryManager& Smmu() {
        return system.Host1x().MemoryManager();
    }
    void Wait() {
        REQUIRE(system.GPU().WaitForIdle());
    }
    DAddr DeviceOf(u64 cpu_address) {
        return registry.DeviceAddressOf(cpu_address).value_or(0);
    }
    bool Mapped(DAddr address) {
        return Smmu().GetPointer<u8>(address) != nullptr;
    }
    /// The memory of [cpu, +size) is destroyed, as nx2:gpu 102 does.
    void DestroyPool() {
        registry.UnmapMemory(pool, PoolSize);
        registry.ReleaseBacking(pool, PoolSize);
        Wait();
    }

    ScopedSystemTestContext environment;
    Settings::RendererBackend backend = Settings::values.renderer_backend.GetValue();
    TeardownWindow window;
    CacheRecorder caches;
    Core::System system;
    std::optional<Kernel::KThread> bootstrap;
    Kernel::KProcess* process{};
    std::unique_ptr<Service::Nvidia::Module> module;
    Service::Nvidia::NvCore::SessionId session{};
    std::vector<Service::Nvidia::DeviceFD> files;
    Nx2GpuMemoryRegistry& registry = Nx2GpuMemoryRegistry::Get();
    u64 backing{}; ///< The GPU-only region's own memory
    u64 pool{};    ///< The game's memory
    DAddr pool_device{};
};

using Kind = CacheRecorder::Kind;

} // namespace

// Street Fighter 6 maps textures tile by tile (nx2:gpu 216) at ever new offsets and sizes of memory
// that lives as long as the game. Each tile's device range stayed until the memory was destroyed,
// and the SMMU space ran out after 70 minutes.
TEST_CASE("Switch 2 tiles below the idle limit do exactly what ordinary mappings do",
          "[core][nvdrv][nx2_tiles]") {
    struct Trace {
        std::vector<CacheRecorder::Event> events;
        std::vector<DAddr> lookups;
        DAddr next{};
        bool operator==(const Trace&) const = default;
    };
    const auto run = [](bool tiles) {
        TileSystem f{2, Service::Nvidia::Devices::Nx2IdleTileLimit};
        Trace trace;
        const auto map = [&](u64 gpu, u64 cpu, u64 size) {
            if (tiles) {
                f.registry.MapTile(gpu, cpu, size);
            } else {
                f.registry.MapAt(gpu, cpu, size);
            }
        };
        for (u64 i = 0; i < 300; ++i) {
            const u64 size = 0x10000 * (1 + i % 8);
            const u64 offset = 0x1000 * ((i * 37) % 384);
            map(f.Region + offset, f.pool + offset, size);
            trace.lookups.push_back(f.DeviceOf(f.pool + offset + 0x1000));
            if (i % 7 == 3) {
                f.registry.MapAt(f.OtherRegion, f.pool + offset + 0x2000, 0x1000, true);
            }
            if (i % 5 == 0) {
                f.registry.Unmap(f.Region + offset, size);
            } else {
                map(f.Region + offset, f.backing + offset, size);
            }
            trace.lookups.push_back(f.DeviceOf(f.backing + offset));
            f.Wait();
        }
        trace.events = f.caches.events;
        trace.next = f.Smmu().Allocate(0x20000);
        CHECK(f.caches.Count(Kind::Drop) == 0);
        CHECK(f.caches.Count(Kind::Flush) == 0);
        return trace;
    };
    const Trace ordinary = run(false);
    REQUIRE_FALSE(ordinary.events.empty());
    CHECK(run(true) == ordinary);
}

TEST_CASE("Switch 2 tile maps at ever new offsets and sizes stay in bounded device space",
          "[core][nvdrv][nx2_tiles]") {
    constexpr u64 limit = 32_MiB;
    TileSystem f{2, limit};
    DAddr highest = 0;
    u64 wrong = 0;
    for (u64 i = 0; i < 30000; ++i) {
        // Kept, the 6144 different ranges take 1.9 GiB.
        const u64 size = 0x10000 * (1 + i % 8);
        const u64 offset = 0x1000 * ((i / 8 * 37) % 384);
        // Unmapped, the region shows its own memory again: two maps a turn.
        for (const u64 memory : {f.pool, f.backing}) {
            f.registry.MapTile(f.Region + offset, memory + offset, size);
            const DAddr device = f.DeviceOf(memory + offset);
            highest = (std::max)(highest, device);
            wrong += f.Smmu().GetPointer<u8>(device) ==
                             f.process->GetMemory().GetPointer(
                                 Common::ProcessAddress{memory + offset})
                         ? 0
                         : 1;
        }
        if (i % 16 == 0) {
            f.Wait();
        }
    }
    f.Wait();
    CHECK(wrong == 0);
    CHECK(f.caches.Count(Kind::Drop) > 1000);
    CHECK(f.caches.Count(Kind::Flush) == 0);
    // What is live and on its way back to the allocator comes on top of the limit.
    CHECK(highest < f.pool_device + limit + 32_MiB);
}

TEST_CASE("A Switch 2 tile's device range a GPU mapping reaches is not reclaimed",
          "[core][nvdrv][nx2_tiles]") {
    TileSystem f{GENERATE(1, 2), 0};
    constexpr u64 size = 0x30000;
    const u64 tile = f.pool + 0x40000;
    f.registry.MapTile(f.Region, tile, size);
    const DAddr device = f.DeviceOf(tile);
    REQUIRE(device != 0);
    REQUIRE(device != f.pool_device + 0x40000);
    const auto check_kept = [&] {
        f.Wait();
        CHECK(f.DeviceOf(tile) == device);
        CHECK(f.Mapped(device));
        CHECK(f.caches.Count(Kind::Drop) == 0);
    };

    SECTION("mapped elsewhere too, and unmapped there in parts") {
        f.registry.MapTile(f.OtherRegion, tile, size);
        f.registry.MapTile(f.Region, tile, size);
        f.registry.Unmap(f.Region, size);
        f.registry.Unmap(f.OtherRegion, 0x10000);
        f.registry.Unmap(f.OtherRegion + 0x20000, 0x10000);
        check_kept();
        f.registry.Unmap(f.OtherRegion + 0x10000, 0x10000);
    }
    SECTION("a native image inside it") {
        f.registry.MapAt(f.OtherRegion, tile + 0x10000, 0x8000, true);
        f.registry.Unmap(f.Region, size);
        check_kept();
        CHECK(f.registry.DeviceAddressOfGpu(f.OtherRegion) == device + 0x10000);
        f.registry.Unmap(f.OtherRegion, 0x8000);
    }
    f.Wait();
    // Reclaimed once, by the last address space: dropped while mapped, without a flush.
    REQUIRE(f.caches.Count(Kind::Drop) == 1);
    CHECK(f.caches.Count(Kind::Flush) == 0);
    const auto drop = std::ranges::find(f.caches.events, Kind::Drop, &CacheRecorder::Event::kind);
    CHECK(*drop == CacheRecorder::Event{Kind::Drop, device, size, true});
    // Its padding too, where images of the range before may reach.
    REQUIRE(std::next(drop) != f.caches.events.end());
    CHECK(*std::next(drop) ==
          CacheRecorder::Event{Kind::DropBuffers, device, Nx2DeviceSpace(size), true});
    CHECK_FALSE(f.Mapped(device));
    // Lookups find the memory through the mapping that stays.
    CHECK(f.DeviceOf(tile) == f.pool_device + 0x40000);
    // Nothing is left of it when the memory goes.
    f.DestroyPool();
    CHECK(f.caches.Count(Kind::Drop) == 1);
}

TEST_CASE("Switch 2 tiles reclaim the longest unused device range first",
          "[core][nvdrv][nx2_tiles]") {
    constexpr u64 size = 0x20000;
    TileSystem f{1, 2 * size};
    const auto use = [&](u64 index) {
        f.registry.MapTile(f.OtherRegion, f.pool + index * size, size);
        return f.DeviceOf(f.pool + index * size);
    };
    const DAddr first = use(1);
    const DAddr second = use(2);
    const DAddr third = use(3);
    f.Wait();
    CHECK(f.caches.Count(Kind::Drop) == 0);
    // Mapped again: the same range, and now the newest.
    CHECK(use(1) == first);
    const DAddr fourth = use(4);
    f.Wait();
    CHECK(f.caches.Count(Kind::Drop) == 1);
    CHECK_FALSE(f.Mapped(second));
    CHECK(f.Mapped(first));
    CHECK(f.Mapped(third));
    CHECK(f.Mapped(fourth));

    SECTION("mapped as ordinary memory it stays") {
        f.registry.MapAt(f.Region, f.pool + 3 * size, size);
        f.registry.Unmap(f.Region, size);
        for (u64 index = 5; index < 12; ++index) {
            use(index);
        }
        f.Wait();
        CHECK(f.DeviceOf(f.pool + 3 * size) == third);
        // The older one is gone: lookups find the memory's own range.
        CHECK(f.DeviceOf(f.pool + size) == f.pool_device + size);
    }
}

TEST_CASE("A reclaimed Switch 2 tile uncovers the range that starts at the same address",
          "[core][nvdrv][nx2_tiles]") {
    TileSystem f{GENERATE(1, 2), 0};
    f.registry.MapTile(f.Region, f.pool, 0x30000);
    REQUIRE(f.DeviceOf(f.pool) != f.pool_device);
    f.registry.MapTile(f.OtherRegion, f.pool, 0x10000);
    const DAddr newest = f.DeviceOf(f.pool);
    f.registry.Unmap(f.Region, 0x30000);
    CHECK(f.DeviceOf(f.pool) == newest);
    f.registry.Unmap(f.OtherRegion, 0x10000);
    CHECK(f.DeviceOf(f.pool) == f.pool_device);
    CHECK(f.DeviceOf(f.pool + 0x30000) == f.pool_device + 0x30000);
}

TEST_CASE("A reclaimed Switch 2 device address is used again only when nothing refers to it",
          "[core][nvdrv][nx2_tiles]") {
    TileSystem f{1, 0};
    constexpr u64 size = 0x20000;
    auto& smmu = f.Smmu();
    // Addresses the allocator would hand out next for this size, given back unused.
    const auto next = [&] {
        const DAddr address = smmu.Allocate(size);
        smmu.Free(address, size);
        return address;
    };
    f.caches.hold_operations = true;
    f.registry.MapTile(f.Region, f.pool + 0x40000, size);
    const DAddr device = f.DeviceOf(f.pool + 0x40000);
    f.Wait();
    auto* const guest = smmu.GetPointer<u8>(device);
    REQUIRE(guest != nullptr);
    *guest = 0x22;
    // A query report the host GPU has not reached writes through the device address when it lands.
    f.caches.operations.push_back([&] {
        CHECK(next() != device);
        if (auto* const pointer = smmu.GetPointer<u8>(device)) {
            *pointer = 0x11;
        }
    });

    SECTION("a count let go late") {
        smmu.UpdatePagesCachedCount(device + 0x3000, 0x1000, 1); // a cancelled image write-back
        f.registry.Unmap(f.Region, size);
        f.Wait();
        CHECK_FALSE(f.Mapped(device));
        f.caches.HostGpuDone();
        CHECK(next() != device);
        smmu.UpdatePagesCachedCount(device + 0x3000, 0x1000, -1);
        // The next one to be reclaimed frees both.
        f.registry.MapTile(f.Region, f.pool + 0x80000, 0x40000);
        f.registry.Unmap(f.Region, 0x40000);
        f.Wait();
        CHECK(next() != device);
        f.caches.HostGpuDone();
        CHECK(next() == device);
    }
    SECTION("a stream from the range before, which only a drop ends") {
        f.registry.Unmap(f.Region, size);
        f.Wait();
        f.caches.StreamPage(device + 0x3000);
        f.caches.HostGpuDone();
        CHECK(next() != device);
        f.registry.MapTile(f.Region, f.pool + 0x80000, 0x40000);
        f.registry.Unmap(f.Region, 0x40000);
        f.Wait();
        f.caches.HostGpuDone();
        CHECK(next() == device);
    }
    SECTION("only GPU work before it") {
        f.registry.Unmap(f.Region, size);
        f.Wait();
        CHECK_FALSE(f.Mapped(device));
        CHECK(next() != device);
        f.caches.HostGpuDone();
        CHECK(next() == device);
    }
    CHECK(*guest == 0x22);
    CHECK_FALSE(smmu.IsAnyPageCached(device, size));
}

TEST_CASE("The padding of a reclaimed Switch 2 tile is checked too", "[core][nvdrv][nx2_tiles]") {
    TileSystem f{1, 0};
    f.caches.hold_operations = true;
    f.registry.MapTile(f.Region, f.pool + 0x40000, 0x10000);
    const DAddr device = f.DeviceOf(f.pool + 0x40000);
    f.registry.Unmap(f.Region, 0x10000);
    f.Wait();
    f.caches.StreamPage(device + 0x18000);
    f.caches.HostGpuDone();
    CHECK(f.Smmu().Allocate(0x20000) != device);
}

TEST_CASE("The buffer cache forgets a new Switch 2 device address before the GPU reaches it",
          "[core][nvdrv][nx2_tiles]") {
    const int address_spaces = GENERATE(1, 2);
    TileSystem f{address_spaces, 0};
    // Free, but a stream from the range before counts a page of it.
    constexpr u64 space = 0x20000;
    const DAddr device = f.Smmu().Allocate(space);
    f.Smmu().Free(device, space);
    f.caches.StreamPage(device + 0x18000);
    const auto check = [&](u64 gpu_address, u64 size) {
        f.Wait();
        const auto& events = f.caches.events;
        const auto drop =
            std::ranges::find(events, Kind::DropBuffers, &CacheRecorder::Event::kind);
        REQUIRE(drop != events.end());
        CHECK(*drop == CacheRecorder::Event{Kind::DropBuffers, device, space, true});
        CHECK_FALSE(f.Smmu().IsAnyPageCached(device, space));
        // Every address space maps it after that.
        const auto reaches = [&](const auto& event) {
            return event.kind == Kind::Remap && event.address == gpu_address && event.size == size;
        };
        CHECK(std::count_if(events.begin(), drop, reaches) == 0);
        CHECK(std::count_if(drop, events.end(), reaches) == address_spaces);
    };
    const u64 tile = f.pool + 0x40000;
    SECTION("a tile") {
        f.registry.MapTile(f.Region, tile, 0x10000);
        CHECK(f.DeviceOf(tile) == device);
        check(f.Region, 0x10000);
        CHECK(f.caches.Count(Kind::DropBuffers) == 1); // by the address space that made it
        // What the caches hold there now is the tile's.
        f.registry.MapTile(f.OtherRegion, tile, 0x10000);
        f.Wait();
        CHECK(f.DeviceOf(tile) == device);
        CHECK(f.caches.Count(Kind::DropBuffers) == 1);
    }
    SECTION("ordinary memory") {
        f.registry.MapAt(f.Region, tile, 0x10000);
        CHECK(f.DeviceOf(tile) == device);
        check(f.Region, 0x10000);
        CHECK(f.caches.Count(Kind::DropBuffers) == 1);
    }
    SECTION("a sparse region") {
        // The first address space to hear of it gets the address.
        f.registry.CreateSparse(0x8300000000, space);
        f.Wait();
        const auto& events = f.caches.events;
        const CacheRecorder::Event drop{Kind::DropBuffers, device, space, false};
        const auto dropped = std::ranges::find(events, drop);
        REQUIRE(dropped != events.end());
        CHECK(std::ranges::find(events, Kind::Remap, &CacheRecorder::Event::kind) > dropped);
        CHECK_FALSE(f.Smmu().IsAnyPageCached(device, space));
    }
}

TEST_CASE("Destroying memory frees its Switch 2 tiles' device ranges once",
          "[core][nvdrv][nx2_tiles]") {
    constexpr u64 size = 0x20000;
    const int address_spaces = GENERATE(1, 2);
    const auto frees_of = [](const TileSystem& f, DAddr device) {
        return std::ranges::count_if(f.caches.events, [&](const auto& event) {
            return event.kind == Kind::Invalidate && event.address == device && event.mapped;
        });
    };
    SECTION("idle") {
        TileSystem f{address_spaces, 1_GiB};
        f.registry.MapTile(f.Region, f.pool + 0x40000, size);
        const DAddr device = f.DeviceOf(f.pool + 0x40000);
        f.registry.Unmap(f.Region, size);
        f.DestroyPool();
        CHECK_FALSE(f.registry.DeviceAddressOf(f.pool + 0x40000));
        CHECK_FALSE(f.Mapped(device));
        CHECK(frees_of(f, device) == 1);
        // Gone from the unused ones too: a lower limit finds nothing to reclaim.
        Service::Nvidia::Devices::g_nx2_idle_tile_limit = 0;
        f.registry.Unmap(f.OtherRegion, size);
        f.Wait();
        CHECK(f.caches.Count(Kind::Drop) == 0);
        CHECK(frees_of(f, device) == 1);
    }
    SECTION("while a reclaimed one waits for the host GPU") {
        TileSystem f{address_spaces, 0};
        f.caches.hold_operations = true;
        f.registry.MapTile(f.Region, f.pool + 0x40000, size);
        const DAddr device = f.DeviceOf(f.pool + 0x40000);
        f.registry.Unmap(f.Region, size);
        f.DestroyPool();
        CHECK(f.caches.Count(Kind::Drop) == 1);
        CHECK(frees_of(f, device) == 1);
        // The same memory registered again gets another address, until the first is free.
        f.registry.Register(f.pool, f.PoolSize);
        f.registry.MapTile(f.Region, f.pool + 0x40000, size);
        CHECK(f.DeviceOf(f.pool + 0x40000) != device);
        f.Wait();
        f.caches.HostGpuDone();
        const DAddr again = f.Smmu().Allocate(size);
        CHECK(again == device);
        CHECK(f.Smmu().Allocate(size) != device); // freed once
    }
}

TEST_CASE("A Switch 2 tile an image of other memory reaches into isn't reclaimed until it is gone",
          "[core][nvdrv][nx2_tiles]") {
    constexpr u64 size = 0x20000;
    const int address_spaces = GENERATE(1, 2);
    TileSystem f{address_spaces, 0};
    const u64 tile = f.pool + 0x40000;
    f.registry.MapTile(f.Region, tile, size);
    const DAddr device = f.DeviceOf(tile);
    f.caches.reached_into = {device};
    f.registry.Unmap(f.Region, size);
    f.Wait();
    const auto touched = [&] {
        return std::ranges::count_if(f.caches.events, [&](const auto& event) {
            return event.address == device &&
                   (event.kind == Kind::Drop || event.kind == Kind::Invalidate);
        });
    };
    REQUIRE(f.caches.refused == 1);
    CHECK(f.Mapped(device));
    CHECK(touched() == 0);
    // Tried again with each later one, by the address space that gave it up.
    const auto reclaim_another = [&](u64 index) {
        f.registry.MapTile(f.Region, f.pool + 0x80000 + index * size, size);
        f.registry.Unmap(f.Region, size);
        f.Wait();
    };
    reclaim_another(0);
    CHECK(f.caches.refused == 2);
    CHECK(f.caches.Count(Kind::Drop) == 1);
    CHECK(f.Mapped(device));
    CHECK(touched() == 0);

    SECTION("the image goes") {
        f.caches.reached_into.clear();
        reclaim_another(1);
        CHECK_FALSE(f.Mapped(device));
        CHECK(touched() == 2);
        const std::array free{f.Smmu().Allocate(size), f.Smmu().Allocate(size)};
        CHECK(std::ranges::count(free, device) == 1);
        f.DestroyPool();
        CHECK(touched() == 2);
    }
    SECTION("the game maps the tile again") {
        // Another address space has its own ranges held; the first to map makes a new one.
        f.registry.MapTile(f.OtherRegion, tile, size);
        const DAddr again = f.DeviceOf(tile);
        CHECK((again == device) == (address_spaces == 1));
        f.caches.reached_into.clear();
        reclaim_another(1);
        CHECK(f.Mapped(again));
        CHECK(f.DeviceOf(tile) == again);
        CHECK(f.Smmu().GetPointer<u8>(again) ==
              f.process->GetMemory().GetPointer(Common::ProcessAddress{tile}));
        f.registry.Unmap(f.OtherRegion, size);
        f.Wait();
        CHECK_FALSE(f.Mapped(device));
        CHECK_FALSE(f.Mapped(again));
    }
    SECTION("its memory is destroyed") {
        f.DestroyPool();
        CHECK_FALSE(f.Mapped(device));
        CHECK(f.Smmu().Allocate(size) == device);
        CHECK(f.Smmu().Allocate(size) != device); // freed once
    }
    SECTION("its memory is destroyed with the reclaim still queued") {
        f.registry.MapTile(f.Region, f.pool + 0x100000, size);
        const DAddr second = f.DeviceOf(f.pool + 0x100000);
        f.Wait();
        f.caches.reached_into.push_back(second);
        f.registry.Unmap(f.Region, size);
        f.DestroyPool();
        CHECK_FALSE(f.Mapped(second));
        CHECK_FALSE(f.Mapped(device));
    }
}

TEST_CASE("Switch 2 tiles held by images count towards the idle limit",
          "[core][nvdrv][nx2_tiles]") {
    constexpr u64 size = 0x20000;
    TileSystem f{1, 2 * size};
    const auto use = [&](u64 index) {
        f.registry.MapTile(f.Region, f.pool + index * size, size);
        f.Wait();
        return f.DeviceOf(f.pool + index * size);
    };
    const DAddr first = use(1);
    const DAddr second = use(2);
    const DAddr third = use(3);
    f.caches.reached_into = {first};
    const DAddr fourth = use(4); // 1, 2 and 3 are unused: 1 is tried, and held
    REQUIRE(f.caches.refused == 1);
    const DAddr fifth = use(5); // 1 is held and 2, 3 and 4 unused
    CHECK(f.Mapped(first));
    CHECK_FALSE(f.Mapped(second));
    CHECK_FALSE(f.Mapped(third));
    CHECK(f.Mapped(fourth));
    CHECK(f.Mapped(fifth));
    f.caches.reached_into.clear();
    use(6);
    CHECK_FALSE(f.Mapped(first));
}

TEST_CASE("Switch 2 tiles held by images leave the others half of the idle limit",
          "[core][nvdrv][nx2_tiles]") {
    constexpr u64 size = 0x20000;
    TileSystem f{1, 0};
    const auto use = [&](u64 index) {
        f.registry.MapTile(f.Region, f.pool + index * size, size);
        f.Wait();
        const DAddr device = f.DeviceOf(f.pool + index * size);
        f.caches.reached_into.push_back(device);
        return device;
    };
    std::vector<DAddr> held;
    for (u64 index = 1; index <= 5; ++index) {
        held.push_back(use(index));
    }
    use(6);
    REQUIRE(f.caches.refused >= 5);
    Service::Nvidia::Devices::g_nx2_idle_tile_limit = 4 * size;
    f.caches.reached_into = held;
    const auto free = [&](u64 index) {
        f.registry.MapTile(f.Region, f.pool + index * size, size);
        f.Wait();
        return f.DeviceOf(f.pool + index * size);
    };
    const DAddr first = free(7);
    const DAddr second = free(8);
    free(9);
    CHECK(f.Mapped(first)); // Two unused ones stay
    CHECK(f.Mapped(second));
    free(10);
    CHECK_FALSE(f.Mapped(first));
    CHECK(f.Mapped(second));
    CHECK(std::ranges::all_of(held, [&](DAddr device) { return f.Mapped(device); }));
}

TEST_CASE("Closing with Switch 2 tiles waiting to be reclaimed runs nothing late",
          "[core][nvdrv][nx2_tiles]") {
    constexpr u64 size = 0x20000;
    TileSystem f{2, 0};
    f.caches.hold_operations = true;
    f.registry.MapTile(f.Region, f.pool + 0x40000, size);
    const DAddr device = f.DeviceOf(f.pool + 0x40000);
    SECTION("the address spaces close first") {
        f.registry.Unmap(f.Region, size);
        f.Wait();
        f.module->GetContainer().CloseSession(f.session);
        f.module.reset();
        f.caches.HostGpuDone();
        CHECK(f.Smmu().Allocate(size) == device);
    }
    SECTION("the GPU stops with the reclaim still queued") {
        f.system.GPU().NotifyShutdown();
        f.registry.Unmap(f.Region, size);
        CHECK(f.caches.Count(Kind::Drop) == 0);
    }
    SECTION("the host GPU never gets there") {
        f.registry.Unmap(f.Region, size);
        f.Wait();
        CHECK(f.caches.operations.size() == 1);
    }
}
