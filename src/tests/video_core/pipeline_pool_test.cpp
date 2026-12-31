// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstdint>
#include <memory>
#include <unordered_set>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/vk_pipeline_pool.h"

namespace {
struct alignas(64) DummyPipeline {
    std::byte payload[24576];
    u64 id{};
};
} // Anonymous namespace

TEST_CASE("PipelineSlabPool allocates across slabs, reuses slots, and resets when empty",
          "[video_core][pipeline_pool]") {
    Vulkan::PipelineSlabPool<DummyPipeline, 4> pool;

    std::vector<DummyPipeline*> ptrs;
    std::unordered_set<uintptr_t> seen;
    for (u64 i = 0; i < 10; ++i) {
        void* raw = pool.Allocate(sizeof(DummyPipeline));
        REQUIRE(raw != nullptr);
        const auto addr = reinterpret_cast<uintptr_t>(raw);
        CHECK((addr % alignof(DummyPipeline)) == 0);
        CHECK(seen.insert(addr).second);
        auto* obj = std::construct_at(static_cast<DummyPipeline*>(raw));
        obj->id = i;
        ptrs.push_back(obj);
    }

    // Deallocating one object returns its slot to the freelist for immediate reuse.
    DummyPipeline* recycled = ptrs.back();
    ptrs.pop_back();
    std::destroy_at(recycled);
    pool.Deallocate(recycled, sizeof(DummyPipeline));

    void* reallocated = pool.Allocate(sizeof(DummyPipeline));
    CHECK(reallocated == recycled);
    auto* re_obj = std::construct_at(static_cast<DummyPipeline*>(reallocated));
    ptrs.push_back(re_obj);

    // Deallocating all live objects frees every slab cleanly; subsequent allocations still work.
    for (DummyPipeline* obj : ptrs) {
        std::destroy_at(obj);
        pool.Deallocate(obj, sizeof(DummyPipeline));
    }
    ptrs.clear();

    void* after_reset = pool.Allocate(sizeof(DummyPipeline));
    REQUIRE(after_reset != nullptr);
    auto* final_obj = std::construct_at(static_cast<DummyPipeline*>(after_reset));
    std::destroy_at(final_obj);
    pool.Deallocate(final_obj, sizeof(DummyPipeline));
}

TEST_CASE("SpirvByteArena stores empty, small, multi-chunk, and oversize blobs safely",
          "[video_core][pipeline_pool]") {
    Vulkan::SpirvByteArena arena;

    CHECK(arena.Store({}).bytes.empty());

    std::vector<u8> small_a(1024, 0x3A);
    std::vector<u8> big_chunk(Vulkan::SpirvByteArena::ChunkBytes - 512, 0x5B);
    std::vector<u8> small_b(2048, 0x7C);
    std::vector<u8> oversize(Vulkan::SpirvByteArena::ChunkBytes + 123, 0x9D);

    auto alloc_a = arena.Store(small_a);
    auto alloc_big = arena.Store(big_chunk);
    auto alloc_b = arena.Store(small_b);
    auto alloc_over = arena.Store(oversize);

    CHECK(std::equal(alloc_a.bytes.begin(), alloc_a.bytes.end(), small_a.begin(), small_a.end()));
    CHECK(std::equal(alloc_big.bytes.begin(), alloc_big.bytes.end(), big_chunk.begin(),
                     big_chunk.end()));
    CHECK(std::equal(alloc_b.bytes.begin(), alloc_b.bytes.end(), small_b.begin(), small_b.end()));
    CHECK(std::equal(alloc_over.bytes.begin(), alloc_over.bytes.end(), oversize.begin(),
                     oversize.end()));

    // Releasing retired non-current allocations clears their handles safely and frees dead chunks.
    arena.Release(alloc_a);
    arena.Release(alloc_big);
    arena.Release(alloc_over);
    CHECK(alloc_a.bytes.empty());
    CHECK(alloc_big.bytes.empty());
    CHECK(alloc_over.bytes.empty());
    CHECK(std::equal(alloc_b.bytes.begin(), alloc_b.bytes.end(), small_b.begin(), small_b.end()));
    arena.Release(alloc_b);

    arena.Clear();
    const auto alloc_after = arena.Store(small_a);
    CHECK(std::equal(alloc_after.bytes.begin(), alloc_after.bytes.end(), small_a.begin(),
                     small_a.end()));

    // Oversize first allocation at index 0 and fill-release-rotate cycles remain valid.
    Vulkan::SpirvByteArena edge_arena;
    auto first_over = edge_arena.Store(oversize);
    CHECK(first_over.chunk_index == 0);
    edge_arena.Release(first_over);
    CHECK(first_over.bytes.empty());

    std::vector<u8> full_chunk(Vulkan::SpirvByteArena::ChunkBytes, 0x2F);
    auto fill = edge_arena.Store(full_chunk);
    edge_arena.Release(fill);
    auto rotated = edge_arena.Store(small_a);
    CHECK(std::equal(rotated.bytes.begin(), rotated.bytes.end(), small_a.begin(), small_a.end()));
    edge_arena.Release(rotated);
}

TEST_CASE("SpirvByteArena reuses freed ranges in partly live chunks",
          "[video_core][pipeline_pool]") {
    constexpr size_t SlotCount = 512;
    constexpr size_t SlotBytes = 8ULL << 10;
    static_assert(SlotCount * SlotBytes == Vulkan::SpirvByteArena::ChunkBytes);

    Vulkan::SpirvByteArena arena;
    std::vector<Vulkan::SpirvByteArena::Allocation> slots(SlotCount);
    std::vector<u8> expected(SlotCount);
    std::vector<u8> scratch(SlotBytes);

    const auto fill_slot = [&](size_t idx, u8 value) {
        std::fill(scratch.begin(), scratch.end(), value);
        slots[idx] = arena.Store(scratch);
        expected[idx] = value;
    };
    const auto check_slot = [&](size_t idx) {
        REQUIRE(slots[idx].bytes.size() == SlotBytes);
        CHECK(std::all_of(slots[idx].bytes.begin(), slots[idx].bytes.end(),
                          [&](u8 b) { return b == expected[idx]; }));
    };

    for (size_t i = 0; i < SlotCount; ++i) {
        fill_slot(i, static_cast<u8>(i & 0xFF));
    }
    REQUIRE(arena.BackingBytes() == Vulkan::SpirvByteArena::ChunkBytes);

    // Repeatedly release every other allocation and refill: backing storage stays bounded to a
    // single chunk while surviving and newly written spans stay intact.
    for (u8 round = 1; round <= 6; ++round) {
        for (size_t i = 0; i < SlotCount; i += 2) {
            arena.Release(slots[i]);
            CHECK(slots[i].bytes.empty());
        }
        for (size_t i = 1; i < SlotCount; i += 2) {
            check_slot(i);
        }
        for (size_t i = 0; i < SlotCount; i += 2) {
            fill_slot(i, static_cast<u8>((i + round * 37) & 0xFF));
        }
        CHECK(arena.BackingBytes() == Vulkan::SpirvByteArena::ChunkBytes);
        for (size_t i = 0; i < SlotCount; ++i) {
            check_slot(i);
        }
    }

    // Releasing two adjacent 8 KiB slots coalesces them so a 16 KiB blob fits without growing.
    arena.Release(slots[10]);
    arena.Release(slots[11]);
    std::vector<u8> doubled(SlotBytes * 2, 0xE7);
    auto merged = arena.Store(doubled);
    CHECK(arena.BackingBytes() == Vulkan::SpirvByteArena::ChunkBytes);
    REQUIRE(merged.bytes.size() == doubled.size());
    CHECK(std::all_of(merged.bytes.begin(), merged.bytes.end(), [](u8 b) { return b == 0xE7; }));

    arena.Release(merged);
    for (size_t i = 0; i < SlotCount; ++i) {
        arena.Release(slots[i]);
    }
}
