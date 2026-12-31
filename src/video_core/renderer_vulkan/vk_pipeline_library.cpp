// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <exception>
#include <thread>
#include <vector>

#include "common/logging.h"
#include "video_core/renderer_vulkan/vk_pipeline_library.h"

namespace Vulkan {

namespace {
void StoreMax(std::atomic<u64>& target, u64 value) {
    u64 previous = target.load(std::memory_order_relaxed);
    while (previous < value &&
           !target.compare_exchange_weak(previous, value, std::memory_order_relaxed)) {
    }
}

double Ms(u64 ns) {
    return static_cast<double>(ns) / 1'000'000.0;
}

constexpr std::array<const char*, 2> PART_NAMES{"pre-rasterization", "fragment"};
} // Anonymous namespace

std::shared_ptr<const GplLibrary> GraphicsPipelineLibraryCache::GetOrCreate(
    GplPart part, const std::string& key, const Builder& build, u64 name) {
    const size_t index = static_cast<size_t>(part);
    std::shared_ptr<Entry> entry;
    bool owner = false;
    {
        std::scoped_lock lock{mutex};
        auto [it, inserted] = entries.try_emplace(key);
        if (inserted) {
            it->second = std::make_shared<Entry>();
            owner = true;
        }
        entry = it->second;
    }
    if (!owner) {
        std::unique_lock lock{entry->mutex};
        if (!entry->done) {
            waited[index].fetch_add(1, std::memory_order_relaxed);
            entry->condition.wait(lock, [&] { return entry->done; });
        }
        hits[index].fetch_add(1, std::memory_order_relaxed);
        return entry->library;
    }
    const auto begin = std::chrono::steady_clock::now();
    std::shared_ptr<const GplLibrary> library;
    try {
        library = std::make_shared<const GplLibrary>(build());
        if (!library->pipeline) {
            library.reset();
        }
    } catch (const std::exception& exception) {
        LOG_ERROR(Render_Vulkan, "GPL {} library {:016x} failed: {}", PART_NAMES[index], name,
                  exception.what());
        library.reset();
    } catch (...) {
        LOG_ERROR(Render_Vulkan, "GPL {} library {:016x} failed", PART_NAMES[index], name);
        library.reset();
    }
    const u64 ns = static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now() - begin)
                                        .count());
    if (library) {
        built[index].fetch_add(1, std::memory_order_relaxed);
        total_libraries.fetch_add(1, std::memory_order_relaxed);
        build_ns[index].fetch_add(ns, std::memory_order_relaxed);
        StoreMax(build_max_ns[index], ns);
        if (ns > 2'000'000 && logged_builds.fetch_add(1, std::memory_order_relaxed) < 400) {
            LOG_INFO(Render_Vulkan, "GPL {} library {:016x} built in {:.1f} ms", PART_NAMES[index],
                     name, Ms(ns));
        }
    } else {
        failed[index].fetch_add(1, std::memory_order_relaxed);
    }
    {
        std::scoped_lock lock{entry->mutex};
        entry->library = library;
        entry->done = true;
    }
    entry->condition.notify_all();
    return library;
}

void GraphicsPipelineLibraryCache::RecordLink(std::chrono::nanoseconds time) {
    const u64 ns = static_cast<u64>(time.count());
    link_count.fetch_add(1, std::memory_order_relaxed);
    link_ns.fetch_add(ns, std::memory_order_relaxed);
    StoreMax(link_max_ns, ns);
}

void GraphicsPipelineLibraryCache::RecordFallback() {
    fallbacks.fetch_add(1, std::memory_order_relaxed);
}

void GraphicsPipelineLibraryCache::Report() {
    const auto now = std::chrono::steady_clock::now();
    if (now - window < std::chrono::seconds{10}) {
        return;
    }
    window = now;
    const auto take = [](auto& counter) { return counter.exchange(0, std::memory_order_relaxed); };
    const u32 pre_built = take(built[0]);
    const u32 frag_built = take(built[1]);
    const u32 pre_hits = take(hits[0]);
    const u32 frag_hits = take(hits[1]);
    const u32 fast_links = take(link_count);
    const u32 pre_failed = take(failed[0]);
    const u32 frag_failed = take(failed[1]);
    const u32 fallback_count = take(fallbacks);
    if (pre_built == 0 && frag_built == 0 && pre_hits == 0 && frag_hits == 0 && fast_links == 0 &&
        pre_failed == 0 && frag_failed == 0 && fallback_count == 0) {
        return;
    }
    const u32 pre_waited = take(waited[0]);
    const u32 frag_waited = take(waited[1]);
    const u64 pre_ns = take(build_ns[0]);
    const u64 frag_ns = take(build_ns[1]);
    const u64 pre_max = take(build_max_ns[0]);
    const u64 frag_max = take(build_max_ns[1]);
    const u64 fast_ns = take(link_ns);
    const u64 fast_max = take(link_max_ns);
    const auto mean = [](u64 total, u32 count) {
        return count == 0 ? 0.0 : Ms(total) / static_cast<double>(count);
    };
    LOG_INFO(Render_Vulkan,
             "GPL in the last 10 s: libraries built pre-raster {} ({:.0f} ms, max {:.1f} ms), "
             "fragment {} ({:.0f} ms, max {:.1f} ms); cache hits pre-raster {} (waited {}), "
             "fragment {} (waited {}); failed {}/{}; fast links {} (mean {:.3f} ms, max {:.3f} "
             "ms); monolithic fallbacks {}; {} libraries cached",
             pre_built, Ms(pre_ns), Ms(pre_max), frag_built, Ms(frag_ns), Ms(frag_max), pre_hits,
             pre_waited, frag_hits, frag_waited, pre_failed, frag_failed, fast_links,
             mean(fast_ns, fast_links), Ms(fast_max), fallback_count,
             total_libraries.load(std::memory_order_relaxed));
}

size_t GraphicsPipelineLibraryCache::PruneUnused() {
    std::scoped_lock lock{mutex};
    const size_t pruned = std::erase_if(entries, [](const auto& item) {
        Entry& entry = *item.second;
        std::scoped_lock entry_lock{entry.mutex};
        return item.second.use_count() == 1 && entry.done && entry.library &&
               entry.library.use_count() == 1;
    });
    total_libraries.fetch_sub(pruned, std::memory_order_relaxed);
    return pruned;
}

size_t GraphicsPipelineLibraryCache::Clear(const std::function<void()>& on_progress) {
    std::vector<std::shared_ptr<const GplLibrary>> libs;
    {
        std::scoped_lock lock{mutex};
        libs.reserve(entries.size());
        for (auto& [key, entry] : entries) {
            std::scoped_lock entry_lock{entry->mutex};
            if (entry->library) {
                libs.push_back(std::move(entry->library));
            }
        }
        entries.clear();
        total_libraries.store(0, std::memory_order_relaxed);
    }
    if (libs.empty()) {
        return 0;
    }
    constexpr size_t ChunkSize = 64;
    const size_t worker_count =
        std::min<size_t>(std::max<size_t>(1, std::thread::hardware_concurrency()),
                         std::max<size_t>(1, libs.size() / ChunkSize));
    if (worker_count <= 1) {
        size_t destroyed = 0;
        for (auto& lib : libs) {
            lib.reset();
            if (++destroyed % ChunkSize == 0 && on_progress) {
                on_progress();
            }
        }
        if (on_progress) {
            on_progress();
        }
        return libs.size();
    }
    std::atomic<size_t> next_index{0};
    const auto worker = [&] {
        for (;;) {
            const size_t begin = next_index.fetch_add(ChunkSize, std::memory_order_relaxed);
            if (begin >= libs.size()) {
                break;
            }
            const size_t end = std::min(begin + ChunkSize, libs.size());
            for (size_t i = begin; i < end; ++i) {
                libs[i].reset();
            }
            if (on_progress) {
                on_progress();
            }
        }
    };
    std::vector<std::jthread> threads;
    try {
        threads.reserve(worker_count - 1);
        for (size_t i = 1; i < worker_count; ++i) {
            threads.emplace_back(worker);
        }
    } catch (...) {
        // Fall back to draining remaining chunks on the calling thread without terminating.
    }
    worker();
    threads.clear();
    if (on_progress) {
        on_progress();
    }
    return libs.size();
}

} // namespace Vulkan
