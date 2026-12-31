// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstring>
#include <map>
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
/// allocation count and coalesced freed byte ranges so partly live chunks reuse evicted space
/// in O(log N) best-fit order, while fully retired chunks are reclaimed immediately.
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
            chunk->capacity = bytes.size();
            chunk->used = bytes.size();
            chunk->live = 1;
            chunk->oversize = true;
            dst = chunk->data.get();
            chunks.push_back(std::move(chunk));
            chunk_idx = chunks.size() - 1;
        } else if (const auto size_it = free_by_size.lower_bound(bytes.size());
                   size_it != free_by_size.end()) {
            const size_t range_size = size_it->first;
            const size_t range_off = size_it->second.offset;
            chunk_idx = size_it->second.chunk_index;
            auto& chunk = *chunks[chunk_idx];
            chunk.free_by_offset.erase(range_off);
            free_by_size.erase(size_it);
            if (range_size > bytes.size()) {
                try {
                    InsertFreeRange(chunk_idx, range_off + bytes.size(),
                                    range_size - bytes.size());
                } catch (...) {
                    // Range will still be reclaimed when the chunk's live count reaches zero.
                }
            }
            dst = chunk.data.get() + range_off;
            ++chunk.live;
        } else {
            if (!current || chunks[current_index]->used + bytes.size() > ChunkBytes) {
                const bool had_current = current != nullptr;
                const size_t prev_index = current_index;
                auto chunk = std::make_unique<Chunk>();
                chunk->data = std::make_unique<u8[]>(ChunkBytes);
                chunk->capacity = ChunkBytes;
                chunks.push_back(std::move(chunk));
                // Commit ownership before updating the active cursor so a throw leaves the
                // previous cursor valid.
                current_index = chunks.size() - 1;
                current = chunks.back()->data.get();
                if (had_current && chunks[prev_index]) {
                    auto& prev = *chunks[prev_index];
                    if (prev.live == 0) {
                        ClearChunkFreeRanges(prev);
                        prev.data.reset();
                        prev.capacity = 0;
                        prev.used = 0;
                    } else if (prev.used < prev.capacity) {
                        try {
                            CoalesceAndInsertFreeRange(prev_index, prev.used,
                                                       prev.capacity - prev.used, false);
                            prev.used = prev.capacity;
                        } catch (...) {
                            // Tail will be reclaimed when prev.live reaches zero.
                        }
                    }
                }
            }
            auto& active = *chunks[current_index];
            dst = current + active.used;
            active.used += bytes.size();
            chunk_idx = current_index;
            ++active.live;
        }
        std::memcpy(dst, bytes.data(), bytes.size());
        return {{dst, bytes.size()}, chunk_idx};
    }

    void Release(Allocation& alloc) noexcept {
        if (alloc.bytes.empty()) {
            return;
        }
        const u8* const ptr = alloc.bytes.data();
        const size_t len = alloc.bytes.size();
        const size_t chunk_idx = alloc.chunk_index;
        alloc = {};
        std::scoped_lock lock{mutex};
        if (chunk_idx >= chunks.size() || !chunks[chunk_idx] || !chunks[chunk_idx]->data) {
            return;
        }
        auto& chunk = *chunks[chunk_idx];
        const bool is_current = current != nullptr && chunk_idx == current_index;
        if (chunk.live == 0) {
            return;
        }
        if (--chunk.live == 0) {
            ClearChunkFreeRanges(chunk);
            if (!is_current || chunk.oversize) {
                chunk.data.reset();
                chunk.capacity = 0;
                chunk.used = 0;
            } else {
                chunk.used = 0;
            }
            return;
        }
        if (chunk.oversize) {
            return;
        }
        const size_t off = static_cast<size_t>(ptr - chunk.data.get());
        try {
            CoalesceAndInsertFreeRange(chunk_idx, off, len, is_current);
        } catch (...) {
            // Range will still be reclaimed when the chunk's live count reaches zero.
        }
    }

    [[nodiscard]] size_t BackingBytes() const {
        std::scoped_lock lock{mutex};
        size_t total = 0;
        for (const auto& chunk : chunks) {
            if (chunk && chunk->data) {
                total += chunk->capacity;
            }
        }
        return total;
    }

    void Clear() {
        std::scoped_lock lock{mutex};
        free_by_size.clear();
        chunks.clear();
        current = nullptr;
        current_index = 0;
    }

private:
    struct FreeRangeRef {
        size_t chunk_index{};
        size_t offset{};
    };

    using FreeBySizeMap = std::multimap<size_t, FreeRangeRef>;

    struct FreeSlot {
        size_t size{};
        FreeBySizeMap::iterator by_size_it;
    };

    struct Chunk {
        std::unique_ptr<u8[]> data;
        size_t capacity{};
        size_t used{};
        size_t live{};
        bool oversize{};
        std::map<size_t, FreeSlot> free_by_offset;
    };

    void InsertFreeRange(size_t chunk_idx, size_t off, size_t len) {
        auto& chunk = *chunks[chunk_idx];
        const auto size_it = free_by_size.emplace(len, FreeRangeRef{chunk_idx, off});
        try {
            chunk.free_by_offset.emplace(off, FreeSlot{len, size_it});
        } catch (...) {
            free_by_size.erase(size_it);
            throw;
        }
    }

    void CoalesceAndInsertFreeRange(size_t chunk_idx, size_t off, size_t len, bool is_current) {
        auto& chunk = *chunks[chunk_idx];
        auto next = chunk.free_by_offset.lower_bound(off);
        if (next != chunk.free_by_offset.begin()) {
            auto prev = std::prev(next);
            if (prev->first + prev->second.size == off) {
                off = prev->first;
                len += prev->second.size;
                free_by_size.erase(prev->second.by_size_it);
                chunk.free_by_offset.erase(prev);
            }
        }
        if (next != chunk.free_by_offset.end() && off + len == next->first) {
            len += next->second.size;
            free_by_size.erase(next->second.by_size_it);
            chunk.free_by_offset.erase(next);
        }
        if (is_current && off + len == chunk.used) {
            chunk.used = off;
            return;
        }
        InsertFreeRange(chunk_idx, off, len);
    }

    void ClearChunkFreeRanges(Chunk& chunk) noexcept {
        for (const auto& [off, slot] : chunk.free_by_offset) {
            free_by_size.erase(slot.by_size_it);
        }
        chunk.free_by_offset.clear();
    }

    mutable std::mutex mutex;
    std::vector<std::unique_ptr<Chunk>> chunks;
    FreeBySizeMap free_by_size;
    u8* current{};
    size_t current_index{};
};

} // namespace Vulkan
