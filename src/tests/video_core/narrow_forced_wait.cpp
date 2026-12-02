// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <future>
#include <memory>
#include <mutex>
#include <thread>

#include <catch2/catch_test_macros.hpp>

#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/core.h"
#include "tests/core/system_test_context.h"
#include "video_core/fence_manager.h"
#include "video_core/gpu.h"
#include "video_core/renderer_null/null_rasterizer.h"

// Named, as in split_fence_wait.cpp: GCC must call the manager through its vtable.
namespace NarrowForcedWaitTest {

struct Cache {
    std::mutex mutex;
    bool downloads = false; ///< Whether the next fence commits a download
    bool HasUncommittedFlushes() const { return downloads; }
    bool HasAsyncFlushWork() const { return downloads; }
    bool ShouldWaitAsyncFlushes() const { return true; }
    void AccumulateFlushes() {}
    void CommitAsyncFlushes() {}
    void PopAsyncFlushes() {}
};

struct Fence : VideoCommon::FenceBase {
    Fence(bool stubbed, u64 tick_) : FenceBase{stubbed}, tick{tick_} {}
    u64 tick;
};

struct Traits {
    using FenceType = std::shared_ptr<Fence>;
    using TextureCacheType = Cache;
    using BufferCacheType = Cache;
    using QueryCacheType = Cache;
    static constexpr bool HAS_ASYNC_CHECK = true;
};

/// A host GPU that only moves when the test says so. `current` is the tick new work records into
/// (each queued fence submits it and starts the next); Finish completes everything so far.
class FenceManager final : public VideoCommon::FenceManager<Traits> {
public:
    FenceManager(VideoCore::RasterizerInterface& rasterizer_, Tegra::GPU& gpu_, Cache& texture,
                 Cache& buffer, Cache& query)
        : VideoCommon::FenceManager<Traits>{rasterizer_, gpu_, texture, buffer, query} {}

    ~FenceManager() override {
        Finish();
        StopFenceThread();
    }

    void Finish() {
        {
            std::scoped_lock lock{mutex};
            done = current;
        }
        cv.notify_all();
    }

    u64 Current() const {
        std::scoped_lock lock{mutex};
        return current;
    }

    std::atomic<u64> fences_made{};
    std::atomic<u64> gpu_tick_waits{};
    std::atomic<u64> waited_tick{};

protected:
    std::shared_ptr<Fence> CreateFence(bool stubbed) override {
        ++fences_made;
        std::scoped_lock lock{mutex};
        return std::make_shared<Fence>(stubbed, current);
    }

    void QueueFence(std::shared_ptr<Fence>& fence) override {
        std::scoped_lock lock{mutex};
        if (!fence->IsStubbed()) {
            ++current;
        }
    }

    bool IsFenceSignaled(std::shared_ptr<Fence>& fence) const override {
        std::scoped_lock lock{mutex};
        return done >= fence->tick;
    }

    void WaitFence(std::shared_ptr<Fence>& fence) override {
        std::unique_lock lock{mutex};
        cv.wait_for(lock, std::chrono::seconds{2}, [&] { return done >= fence->tick; });
    }

    u64 GpuTickNow() override {
        return Current();
    }

    bool GpuTickDone(u64 tick) override {
        std::scoped_lock lock{mutex};
        return done >= tick;
    }

    bool WaitGpuTick(u64 tick) override {
        ++gpu_tick_waits;
        waited_tick = tick;
        std::unique_lock lock{mutex};
        return cv.wait_for(lock, std::chrono::seconds{2}, [&] { return done >= tick; });
    }

private:
    mutable std::mutex mutex;
    std::condition_variable cv;
    u64 current{1};
    u64 done{};
};

struct Fixture {
    ScopedSystemTestContext context;
    Core::System system;
    Tegra::GPU gpu{system, false, false};
    Null::RasterizerNull rasterizer{gpu};
    Cache texture, buffer, query;
    Settings::GpuFenceBehavior previous = Settings::values.gpu_fence_behavior.GetValue();

    Fixture() {
        Settings::values.gpu_fence_behavior.SetValue(Settings::GpuFenceBehavior::Immediate);
    }
    ~Fixture() {
        Settings::values.gpu_fence_behavior.SetValue(previous);
    }
};

static void SignalComputeRelease(FenceManager& manager) {
    VideoCore::g_signaling_compute_release = true;
    manager.SignalFence([] {});
    VideoCore::g_signaling_compute_release = false;
}

static void TriggerAcquireWait(FenceManager& manager) {
    VideoCore::g_trigger_acquire_release = true;
    SCOPE_EXIT { VideoCore::g_trigger_acquire_release = false; };
    manager.WaitPendingFences(true);
}

} // namespace NarrowForcedWaitTest

using namespace NarrowForcedWaitTest;

TEST_CASE("The trigger acquire's forced wait waits only for the last compute release",
          "[video_core][narrow_forced_wait]") {
    Fixture f;
    FenceManager manager{f.rasterizer, f.gpu, f.texture, f.buffer, f.query};
    const u64 release_tick = manager.Current();
    SignalComputeRelease(manager);
    manager.SignalFence([] {}); // later work the acquire does not depend on
    const u64 made = manager.fences_made.load();

    auto waiter = std::async(std::launch::async, [&] { TriggerAcquireWait(manager); });
    SCOPE_EXIT { manager.Finish(); };
    REQUIRE(waiter.wait_for(std::chrono::milliseconds{100}) == std::future_status::timeout);
    manager.Finish();
    REQUIRE(waiter.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
    CHECK(manager.gpu_tick_waits == 1);
    CHECK(manager.waited_tick == release_tick);
    CHECK(manager.fences_made == made); // no fence of its own: nothing drained
}

TEST_CASE("The trigger acquire's forced wait returns at once once the GPU passed the release",
          "[video_core][narrow_forced_wait]") {
    Fixture f;
    FenceManager manager{f.rasterizer, f.gpu, f.texture, f.buffer, f.query};
    SignalComputeRelease(manager);
    manager.Finish();
    const u64 made = manager.fences_made.load();
    TriggerAcquireWait(manager);
    CHECK(manager.gpu_tick_waits == 0);
    CHECK(manager.fences_made == made);
}

TEST_CASE("The trigger acquire's forced wait is full before any compute release",
          "[video_core][narrow_forced_wait]") {
    Fixture f;
    FenceManager manager{f.rasterizer, f.gpu, f.texture, f.buffer, f.query};
    SCOPE_EXIT { manager.Finish(); };
    const u64 made = manager.fences_made.load();
    auto waiter = std::async(std::launch::async, [&] { TriggerAcquireWait(manager); });
    for (int i = 0; i < 200 && manager.fences_made == made; ++i) {
        std::this_thread::sleep_for(std::chrono::milliseconds{1});
    }
    manager.Finish();
    REQUIRE(waiter.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
    CHECK(manager.fences_made == made + 1);
    CHECK(manager.gpu_tick_waits == 0);
}

TEST_CASE("Forced waits keep the full wait outside the narrowed case",
          "[video_core][narrow_forced_wait]") {
    Fixture f;
    FenceManager manager{f.rasterizer, f.gpu, f.texture, f.buffer, f.query};
    SCOPE_EXIT { manager.Finish(); };
    SignalComputeRelease(manager);

    const auto full_wait = [&](auto&& wait) {
        const u64 made = manager.fences_made.load();
        auto waiter = std::async(std::launch::async, wait);
        // The full wait makes a fence and returns once the fencing thread retired it.
        for (int i = 0; i < 200 && manager.fences_made == made; ++i) {
            std::this_thread::sleep_for(std::chrono::milliseconds{1});
        }
        manager.Finish();
        REQUIRE(waiter.wait_for(std::chrono::seconds{2}) == std::future_status::ready);
        CHECK(manager.fences_made == made + 1);
        CHECK(manager.gpu_tick_waits == 0);
    };

    SECTION("another caller") {
        full_wait([&] { manager.WaitPendingFences(true); });
    }
    SECTION("a download that has not landed") {
        f.texture.downloads = true;
        manager.SignalFence([] {});
        f.texture.downloads = false;
        full_wait([&] { TriggerAcquireWait(manager); });
    }
    SECTION("a setting that delays fences") {
        Settings::values.gpu_fence_behavior.SetValue(Settings::GpuFenceBehavior::Accurate);
        full_wait([&] { TriggerAcquireWait(manager); });
    }
}
