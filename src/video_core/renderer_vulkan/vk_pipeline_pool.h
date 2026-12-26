// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstring>
#include <memory>
#include <mutex>
#include <new>
#include <span>
#include <vector>

#include "common/common_types.h"

namespace Vulkan {

/// Slab allocator for fixed-size pipeline objects whose size exceeds the Windows Low-Fragmentation
/// Heap threshold (16 KiB). Grouping objects into contiguous slabs avoids O(N^2) backend-heap
/// coalescing on shutdown while returning all slabs once the last live object is destroyed.
template <typename T, size_t SlabSize = 64>
class PipelineSlabPool {
    struct alignas(alignof(T)) Slot {
        std::byte data[sizeof(T)];
    };

public:
    [[nodiscard]] void* Allocate(size_t size) {
        if (size != sizeof(T)) {
            return ::operator new(size, std::align_val_t{alignof(T)});
        }
        std::scoped_lock lock{mutex};
        if (free_list.empty()) {
            auto slab = std::make_unique<Slot[]>(SlabSize);
            // Reserve capacity for every allocated slot before mutating pool state so Deallocate()
            // never allocates under memory pressure and slab ownership is committed before
            // publishing any slot addresses.
            free_list.reserve((slabs.size() + 1) * SlabSize);
            slabs.reserve(slabs.size() + 1);
            Slot* raw = slab.get();
            slabs.push_back(std::move(slab));
            for (size_t i = SlabSize; i > 0; --i) {
                free_list.push_back(raw[i - 1].data);
            }
        }
        void* ptr = free_list.back();
        free_list.pop_back();
        ++live_count;
        return ptr;
    }

    void Deallocate(void* ptr, size_t size) noexcept {
        if (!ptr) {
            return;
        }
        if (size != sizeof(T)) {
            ::operator delete(ptr, std::align_val_t{alignof(T)});
            return;
        }
        std::scoped_lock lock{mutex};
        free_list.push_back(ptr);
        if (--live_count == 0) {
            free_list.clear();
            slabs.clear();
        }
    }

private:
    std::mutex mutex;
    std::vector<std::unique_ptr<Slot[]>> slabs;
    std::vector<void*> free_list;
    size_t live_count{};
};

/// Chunked byte arena for compressed SPIR-V blobs kept by GraphicsPipelines.
/// Existing spans stay valid until released or Clear()/destruction. Each chunk tracks its live
/// allocation count so retired non-current chunks are reclaimed as soon as their pipelines are
/// evicted or destroyed, while still freeing in bulk instead of tens of thousands of heap calls.
class SpirvByteArena {
public:
    static constexpr size_t ChunkBytes = 4ULL << 20;

    struct Allocation {
        std::span<const u8> bytes{};
        size_t chunk_index{};
    };

    [[nodiscard]] Allocation Store(std::span<const u8> bytes) {
        if (bytes.empty()) {
            return {};
        }
        std::scoped_lock lock{mutex};
        u8* dst{};
        size_t chunk_idx{};
        if (bytes.size() > ChunkBytes) {
            auto chunk = std::make_unique<Chunk>();
            chunk->data = std::make_unique<u8[]>(bytes.size());
            chunk->live = 1;
            dst = chunk->data.get();
            chunks.push_back(std::move(chunk));
            chunk_idx = chunks.size() - 1;
        } else {
            if (!current || offset + bytes.size() > ChunkBytes) {
                const bool had_current = current != nullptr;
                const size_t prev_index = current_index;
                auto chunk = std::make_unique<Chunk>();
                chunk->data = std::make_unique<u8[]>(ChunkBytes);
                chunks.push_back(std::move(chunk));
                // Commit ownership before updating the active cursor so a throw leaves the
                // previous cursor valid.
                current_index = chunks.size() - 1;
                current = chunks.back()->data.get();
                offset = 0;
                if (had_current && chunks[prev_index] && chunks[prev_index]->live == 0) {
                    chunks[prev_index]->data.reset();
                }
            }
            dst = current + offset;
            offset += bytes.size();
            chunk_idx = current_index;
            ++chunks[chunk_idx]->live;
        }
        std::memcpy(dst, bytes.data(), bytes.size());
        return {{dst, bytes.size()}, chunk_idx};
    }

    void Release(Allocation& alloc) noexcept {
        if (alloc.bytes.empty()) {
            return;
        }
        const size_t chunk_idx = alloc.chunk_index;
        alloc = {};
        std::scoped_lock lock{mutex};
        if (chunk_idx >= chunks.size() || !chunks[chunk_idx]) {
            return;
        }
        auto& chunk = *chunks[chunk_idx];
        const bool is_current = current != nullptr && chunk_idx == current_index;
        if (chunk.live > 0 && --chunk.live == 0 && !is_current) {
            chunk.data.reset();
        }
    }

    void Clear() {
        std::scoped_lock lock{mutex};
        chunks.clear();
        current = nullptr;
        current_index = 0;
        offset = 0;
    }

private:
    struct Chunk {
        std::unique_ptr<u8[]> data;
        size_t live{};
    };

    std::mutex mutex;
    std::vector<std::unique_ptr<Chunk>> chunks;
    u8* current{};
    size_t current_index{};
    size_t offset{};
};

} // namespace Vulkan
