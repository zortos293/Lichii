// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-License-Identifier: GPL-2.0-or-later

#include <atomic>
#include <cstdlib>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <source_location>
#include <string_view>
#include <thread>
#include <type_traits>
#include <algorithm>
#include <vector>

#include <boost/container/deque.hpp>

#include "common/address_space.h"
#include "common/address_space.inc"
#include "common/alignment.h"
#include "common/assert.h"
#include "common/div_ceil.h"
#include "common/memory_detect.h"
#include "common/paged_scalar.h"
#include "common/scope_exit.h"
#include "common/settings.h"
#include "core/device_memory.h"
#include "core/device_memory_manager.h"
#include "core/memory.h"
#include "video_core/nx2_fast_draw.h"
#include "video_core/nx2_perf.h"

namespace Core {

namespace {

class MultiAddressContainer {
public:
    MultiAddressContainer() = default;
    ~MultiAddressContainer() = default;

    void GatherValues(u32 start_entry, Common::ScratchBuffer<u32>& buffer) {
        buffer.resize(8);
        const auto add_value = [&buffer](u32 value, size_t index) {
            if (buffer.size() < index + 1)
                buffer.resize(index + 8);
            buffer[index++] = value;
            return index;
        };

        size_t index = 0;
        u32 iter_entry = start_entry;
        Entry* current = &storage[iter_entry - 1];
        index = add_value(current->value, index);
        while (current->next_entry != 0) {
            iter_entry = current->next_entry;
            current = &storage[iter_entry - 1];
            index = add_value(current->value, index);
        }
        buffer.resize(index);
    }

    /// Calls func with each value until it returns false. Returns whether none did.
    template <typename Func>
    bool ForEachValue(u32 start_entry, Func&& func) const {
        for (u32 id = start_entry; id != 0; id = storage[id - 1].next_entry) {
            if (!func(storage[id - 1].value)) {
                return false;
            }
        }
        return true;
    }

    u32 Register(u32 value) {
        return RegisterImplementation(value);
    }

    void Register(u32 value, u32 start_entry) {
        auto entry_id = RegisterImplementation(value);
        u32 iter_entry = start_entry;
        Entry* current = &storage[iter_entry - 1];
        while (current->next_entry != 0) {
            iter_entry = current->next_entry;
            current = &storage[iter_entry - 1];
        }
        current->next_entry = entry_id;
    }

    std::pair<bool, u32> Unregister(u32 value, u32 start_entry) {
        u32 iter_entry = start_entry;
        Entry* previous{};
        Entry* current = &storage[iter_entry - 1];
        Entry* next{};
        bool more_than_one_remaining = false;
        u32 result_start{start_entry};
        size_t count = 0;
        while (current->value != value) {
            count++;
            previous = current;
            iter_entry = current->next_entry;
            current = &storage[iter_entry - 1];
        }
        // Find next
        u32 next_entry = current->next_entry;
        if (next_entry != 0) {
            next = &storage[next_entry - 1];
            more_than_one_remaining = next->next_entry != 0 || previous != nullptr;
        }
        if (previous) {
            previous->next_entry = next_entry;
        } else {
            result_start = next_entry;
        }
        free_entries.emplace_back(iter_entry);
        return std::make_pair(more_than_one_remaining || count > 1, result_start);
    }

    u32 ReleaseEntry(u32 start_entry) {
        Entry* current = &storage[start_entry - 1];
        free_entries.emplace_back(start_entry);
        return current->value;
    }

private:
    u32 RegisterImplementation(u32 value) {
        auto entry_id = GetNewEntry();
        auto& entry = storage[entry_id - 1];
        entry.next_entry = 0;
        entry.value = value;
        return entry_id;
    }
    u32 GetNewEntry() {
        if (!free_entries.empty()) {
            u32 result = free_entries.front();
            free_entries.pop_front();
            return result;
        }
        storage.emplace_back();
        u32 new_entry = static_cast<u32>(storage.size());
        return new_entry;
    }

    struct Entry {
        u32 next_entry{};
        u32 value{};
    };

    std::vector<Entry> storage;
    boost::container::deque<u32> free_entries;
};

struct EmptyAllocator {
    EmptyAllocator([[maybe_unused]] DAddr address) {}
};

} // namespace

// An unmapped read returns zeros. The first 16 are logged with their caller, every one with
// EDEN_NX2_READBLOCK_TRACE=1.
inline void ReportUnmappedRead(DAddr first_unmapped, DAddr address, size_t size,
                               size_t unmapped_bytes, u32 mapping_asid,
                               size_t live_processes, const std::source_location& caller) {
    static const bool trace = [] {
        const char* value = std::getenv("EDEN_NX2_READBLOCK_TRACE");
        return value != nullptr && value[0] == '1';
    }();
    static std::atomic<u32> reported{};
    if (!trace && reported.fetch_add(1, std::memory_order_relaxed) >= 16) {
        return;
    }
    std::string_view file{caller.file_name()};
    if (const size_t slash = file.find_last_of("/\\"); slash != std::string_view::npos && slash > 0) {
        const size_t parent = file.find_last_of("/\\", slash - 1);
        file.remove_prefix(parent == std::string_view::npos ? 0 : parent + 1);
    }
    if (mapping_asid != 0) {
        LOG_ERROR(HW_Memory,
                  "Unmapped Device ReadBlock @ {:#016x} (start address = {:#016x}, size = {}, {} "
                  "bytes unmapped, last mapped under process asid {}, {} live processes) from {}:{}",
                  first_unmapped, address, size, unmapped_bytes, mapping_asid - 1,
                  live_processes, file, caller.line());
    } else {
        LOG_ERROR(HW_Memory,
                  "Unmapped Device ReadBlock @ {:#016x} (start address = {:#016x}, size = {}, {} "
                  "bytes unmapped, no recorded mapping, {} live processes) from {}:{}",
                  first_unmapped, address, size, unmapped_bytes, live_processes, file,
                  caller.line());
    }
}

template <typename DTraits>
struct DeviceMemoryManagerAllocator {
    static constexpr size_t device_virtual_bits = DTraits::device_virtual_bits;
    // Not 0, which means no address. nvmap allocates in 64 KiB pages: starting at one keeps device
    // addresses aligned as the guest's GPU addresses are, which aliasing split buffers needs
    // (RADV binds sparse buffers in 64 KiB blocks).
    static constexpr DAddr first_address = 1ULL << 16;
    static constexpr DAddr max_device_area = 1ULL << device_virtual_bits;

    explicit DeviceMemoryManagerAllocator(size_t physical_pages)
        : main_allocator(first_address), counted_sharers(physical_pages) {}

    Common::FlatAllocator<DAddr, 0, device_virtual_bits> main_allocator;
    MultiAddressContainer multi_dev_address;
    /// For a physical page with several device pages, how many of them are counted: none is the
    /// usual case, and then the list needs no walk. Means nothing for other pages. Needs
    /// watch_guard.
    Common::SparseLargeVector<u32> counted_sharers;
    /// Set until WatchMappedPages counts a new list: more than there are device pages, so the list
    /// is walked.
    static constexpr u32 sharers_not_counted = 1U << 30;

    /// Returns true when vaddr -> vaddr+size is fully contained in the buffer
    template <bool pin_area>
    [[nodiscard]] bool IsInBounds(VAddr addr, u64 size) const noexcept {
        return addr >= 0 && addr + size <= max_device_area;
    }

    // The main allocator only hands out fresh space until it reaches the end of the address space,
    // so a range freed and mapped again every frame would climb through it, and caches keyed by
    // device address would see new memory each time. Freed blocks are kept for the next allocation
    // of the same size instead, up to this many bytes.
    static constexpr size_t max_recycled_bytes = 1ULL << 30;

    std::mutex recycle_mutex;
    std::vector<std::pair<DAddr, size_t>> recycled;
    size_t recycled_bytes = 0;

    DAddr Allocate(size_t size) {
        std::scoped_lock lock(recycle_mutex);
        const auto it = std::find_if(recycled.rbegin(), recycled.rend(),
                                     [size](const auto& block) { return block.second == size; });
        if (it != recycled.rend()) {
            const DAddr address = it->first;
            recycled.erase(std::next(it).base());
            recycled_bytes -= size;
            return address;
        }
        if (const DAddr address = main_allocator.Allocate(size); address != 0) {
            return address;
        }
        // Out of space: give the kept blocks back so the allocator can merge them.
        for (const auto& [address, block_size] : recycled) {
            main_allocator.Free(address, block_size);
        }
        recycled.clear();
        recycled_bytes = 0;
        return main_allocator.Allocate(size);
    }

    void AllocateFixed(DAddr b_address, size_t b_size) {
        main_allocator.AllocateFixed(b_address, b_size);
    }

    void Free(DAddr b_address, size_t b_size) {
        std::scoped_lock lock(recycle_mutex);
        recycled.emplace_back(b_address, b_size);
        recycled_bytes += b_size;
        while (recycled_bytes > max_recycled_bytes) {
            const auto [address, size] = recycled.front();
            recycled.erase(recycled.begin());
            recycled_bytes -= size;
            main_allocator.Free(address, size);
        }
    }
};

template <typename Traits>
DeviceMemoryManager<Traits>::DeviceMemoryManager(const DeviceMemory& device_memory_)
    : physical_base{uintptr_t(device_memory_.buffer.BackingBasePointer())}
    , device_memory_ptr{&device_memory_}
    , device_inter{nullptr}
    , compressed_device_addr(1ULL << ((Settings::values.memory_layout_mode.GetValue() == Settings::MemoryLayout::Memory_4Gb ? physical_min_bits : physical_max_bits) - Memory::LICHII_PAGEBITS))
    , tracked_entries(device_as_size >> Memory::LICHII_PAGEBITS)
    , mapping_asid_plus1(device_as_size >> Memory::LICHII_PAGEBITS)
{
    impl = std::make_unique<DeviceMemoryManagerAllocator<Traits>>(compressed_device_addr.size());
    cached_pages = std::make_unique<CachedPages>();
}

template <typename Traits>
DeviceMemoryManager<Traits>::~DeviceMemoryManager() = default;

template <typename Traits>
void DeviceMemoryManager<Traits>::HintCold(DAddr address, size_t size) {
    // The hint takes the pages out of the working set at once (VirtualUnlock), whether or not
    // the host needs the RAM, and an image made again over them faults them all back in during
    // its upload (Ocarina of Time: 1% lows). Only when RAM is short.
    if (!Common::IsHostLowOnMemory()) {
        return;
    }
    struct Run {
        u64 physical_offset;
        VAddr virtual_address; ///< 0: no CPU mapping known
        u64 size;
    };
    // Images at GPU addresses without memory get placeholder addresses past the device address
    // space, which has no pages to look up.
    constexpr DAddr address_space_end = DAddr{1} << AS_BITS;
    if (address >= address_space_end) {
        return;
    }
    size = static_cast<size_t>((std::min)(DAddr{size}, address_space_end - address));
    std::vector<Run> runs;
    const size_t page_end = Common::DivCeil(address + size, Memory::LICHII_PAGESIZE);
    for (size_t page = address >> Memory::LICHII_PAGEBITS; page < page_end; ++page) {
        const u32 compressed = tracked_entries[page].compressed_physical_ptr;
        if (compressed == 0) {
            continue;
        }
        const u64 physical = u64{compressed - 1} << Memory::LICHII_PAGEBITS;
        const VAddr vaddr = ExtractCPUBacking(page).second;
        if (!runs.empty()) {
            Run& last = runs.back();
            const bool contiguous_view =
                last.virtual_address == 0 ? vaddr == 0 : last.virtual_address + last.size == vaddr;
            if (last.physical_offset + last.size == physical && contiguous_view) {
                last.size += Memory::LICHII_PAGESIZE;
                continue;
            }
        }
        runs.push_back({physical, vaddr, Memory::LICHII_PAGESIZE});
    }
    if (runs.empty()) {
        return;
    }
    if (!cold_hint_worker) {
        cold_hint_worker = std::make_unique<Common::ThreadWorker>(1, "DeviceMemory:ColdHint");
    }
    cold_hint_worker->QueueWork([this, runs = std::move(runs)] {
        for (const Run& run : runs) {
            device_memory_ptr->buffer.HintCold(
                run.physical_offset, run.size,
                run.virtual_address != 0 ? std::optional<size_t>{run.virtual_address}
                                         : std::nullopt);
        }
    });
}

template <typename Traits>
void DeviceMemoryManager<Traits>::BindInterface(DeviceInterface* device_inter_) {
    device_inter = device_inter_;
}

template <typename Traits>
DAddr DeviceMemoryManager<Traits>::Allocate(size_t size) {
    return impl->Allocate(size);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::AllocateFixed(DAddr start, size_t size) {
    return impl->AllocateFixed(start, size);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::Free(DAddr start, size_t size) {
    impl->Free(start, size);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::Map(DAddr address, VAddr virtual_address, size_t size, Asid asid,
                                      bool track) {
    Core::Memory::Memory* process_memory = registered_processes[asid.id];
    size_t start_page_d = address >> Memory::LICHII_PAGEBITS;
    size_t num_pages = Common::AlignUp(size, Memory::LICHII_PAGESIZE) >> Memory::LICHII_PAGEBITS;
    bool counted = false; // a new device page has a count from before
    bool shares = false;  // or shares its memory
    std::vector<std::pair<u32, u32>> joined; // with these, which had it alone
    std::scoped_lock map_lock{map_guard};
    std::optional<Common::ScopedRangeLock> own_lock{std::in_place, counter_guard, address,
                                                    num_pages << Memory::LICHII_PAGEBITS};
    std::unique_lock watch_lock{watch_guard};
    std::unique_lock kept_lock{kept_mutex};
    std::unique_lock mapping_lock{mapping_guard};

    tracked_entries.CommitRegion(start_page_d, start_page_d + num_pages);
    CutContinuityAt(start_page_d);
    for (size_t i = 0; i < num_pages; i++) {
        const VAddr new_vaddress = virtual_address + i * Memory::LICHII_PAGESIZE;
        auto* ptr = process_memory->GetPointerSilent(Common::ProcessAddress(new_vaddress));
        if (const auto kept = kept_pages.find(start_page_d + i);
            kept != kept_pages.end() && ptr != nullptr) [[unlikely]] {
            // The page's memory gets what was written meanwhile before anyone can see it.
            if (kept->second) {
                std::memcpy(ptr, kept->second->data(), sizeof(KeptPage));
                std::atomic_thread_fence(std::memory_order_release);
            }
            kept_pages.erase(kept);
            kept_count.store(kept_pages.size(), std::memory_order_release);
        }
        // One page per run unless tracked below: a run left from an earlier mapping of these
        // device pages would make WalkBlock copy the host memory that followed that mapping.
        tracked_entries.GetUnchecked(start_page_d + i).continuity_tracker = 0;
        mapping_asid_plus1.GetAndFault(start_page_d + i)
            .store(static_cast<u32>(asid.id) + 1U, std::memory_order_release);
        if (ptr == nullptr) [[unlikely]] {
            tracked_entries.GetUnchecked(start_page_d + i).compressed_physical_ptr = 0;
            continue;
        }
        auto phys_addr = static_cast<u32>(GetRawPhysicalAddr(ptr) >> Memory::LICHII_PAGEBITS) + 1U;
        tracked_entries.GetUnchecked(start_page_d + i).compressed_physical_ptr = phys_addr;
        InsertCPUBacking(start_page_d + i, new_vaddress, asid);
        auto& device_entry = compressed_device_addr.GetAndFault(phys_addr - 1U);
        const u32 base_dev = device_entry.load(std::memory_order_relaxed);
        const u32 new_dev = static_cast<u32>(start_page_d + i);
        const bool new_counted = cached_pages->at(new_dev >> subentries_shift)
                                     .Count(new_dev)
                                     .load(std::memory_order_relaxed) != 0;
        counted |= new_counted;
        if (base_dev == 0) [[likely]] {
            device_entry.store(new_dev, std::memory_order_release);
            continue;
        }
        shares = true;
        u32 start_id = base_dev & MULTI_MASK;
        if ((base_dev >> MULTI_FLAG_BITS) == 0) {
            joined.emplace_back(base_dev, phys_addr - 1U);
            impl->counted_sharers.GetAndFault(phys_addr - 1U) = impl->sharers_not_counted;
            start_id = impl->multi_dev_address.Register(base_dev);
            device_entry.store(MULTI_FLAG | start_id, std::memory_order_release);
        }
        impl->multi_dev_address.Register(new_dev, start_id);
        impl->counted_sharers.GetAndFault(phys_addr - 1U) += new_counted ? 1 : 0;
    }
    translation_generation.fetch_add(1, std::memory_order_release);
    if (track) {
        TrackContinuityImpl(address, virtual_address, size, asid);
    }
    mapping_lock.unlock();
    kept_lock.unlock();
    watch_lock.unlock();
    own_lock.reset();
    if (counted || shares) {
        std::ranges::sort(joined);
        WatchMappedPages(start_page_d, num_pages, joined);
    }
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::HasOtherDevicePages(size_t page) const {
    const u32 physical = tracked_entries[page].compressed_physical_ptr;
    return physical != 0 &&
           (compressed_device_addr[physical - 1U].load(std::memory_order_acquire) >>
            MULTI_FLAG_BITS) != 0;
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::OtherDevicePageCounted(size_t page) const {
    if (!HasOtherDevicePages(page)) {
        return false;
    }
    const auto counted = [this](size_t index) {
        return cached_pages->at(index >> subentries_shift)
                   .Count(index)
                   .load(std::memory_order_acquire) != 0;
    };
    const u32 physical = tracked_entries[page].compressed_physical_ptr - 1U;
    if (impl->counted_sharers[physical] == (counted(page) ? 1U : 0U)) {
        return false;
    }
    // The mark belongs to the CPU page: device pages that reach the memory through another CPU
    // address or process have a mark of their own.
    return !impl->multi_dev_address.ForEachValue(
        compressed_device_addr[physical].load(std::memory_order_relaxed) & MULTI_MASK,
        [&](u32 other) {
            return other == page || !counted(other) || !SameCpuPage(page, other);
        });
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::SameCpuPage(size_t page, size_t other) const {
    const VAddr backing = tracked_entries[page].cpu_backing_address;
    const VAddr other_backing = tracked_entries[other].cpu_backing_address;
    if (backing == other_backing) {
        return true;
    }
    // A process can be registered twice.
    const size_t asid = backing >> asid_start_bit;
    const size_t other_asid = other_backing >> asid_start_bit;
    return ((backing ^ other_backing) & guest_mask) == 0 && asid < registered_processes.size() &&
           other_asid < registered_processes.size() && registered_processes[asid] != nullptr &&
           registered_processes[asid] == registered_processes[other_asid];
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::BacksCpuPage(size_t page) const {
    const VAddr backing = tracked_entries[page].cpu_backing_address;
    const size_t asid = backing >> asid_start_bit;
    Memory::Memory* const process_memory =
        asid < registered_processes.size() ? registered_processes[asid] : nullptr;
    return process_memory != nullptr &&
           process_memory->GetPointerSilent(Common::ProcessAddress(backing & guest_mask)) ==
               GetPointer<u8>(static_cast<DAddr>(page) << Memory::LICHII_PAGEBITS);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::ForEachCpuRun(size_t first, size_t count, auto&& wanted,
                                                auto&& func) {
    Asid run_asid{0};
    VAddr run_begin = 0;
    size_t run_bytes = 0;
    const auto end_run = [&] {
        Memory::Memory* const process_memory =
            run_asid.id < registered_processes.size() ? registered_processes[run_asid.id] : nullptr;
        if (run_bytes != 0 && process_memory != nullptr) {
            func(process_memory, run_begin, run_bytes);
        }
        run_bytes = 0;
    };
    for (size_t page = first; page < first + count; ++page) {
        if (tracked_entries[page].compressed_physical_ptr == 0 || !wanted(page)) {
            end_run();
            continue;
        }
        const auto [asid, vaddr] = ExtractCPUBacking(page);
        if (run_bytes != 0 && (asid.id != run_asid.id || vaddr != run_begin + run_bytes)) {
            end_run();
        }
        if (run_bytes == 0) {
            run_asid = asid;
            run_begin = vaddr;
        }
        run_bytes += Memory::LICHII_PAGESIZE;
    }
    end_run();
}

template <typename Traits>
void DeviceMemoryManager<Traits>::WatchMappedPages(size_t first, size_t count,
                                                   std::span<const std::pair<u32, u32>> joined) {
    // A count change that began while its device page was alone marks the CPU page without looking
    // at others. Once its range was free, none is left.
    for (size_t i = 0; i < joined.size();) {
        const u32 begin = joined[i].first;
        u32 end = begin + 1;
        for (++i; i < joined.size() && joined[i].first <= end; ++i) {
            end = joined[i].first + 1;
        }
        const Common::ScopedRangeLock wait{counter_guard, u64{begin} << Memory::LICHII_PAGEBITS,
                                           u64{end - begin} << Memory::LICHII_PAGEBITS};
    }
    const bool mem_change = VideoCommon::Nx2FastDraw::TryBeginMemoryChange();
    bool changed = false;
    {
        Common::ScopedRangeLock own_lock{counter_guard, u64{first} << Memory::LICHII_PAGEBITS,
                                         u64{count} << Memory::LICHII_PAGEBITS};
        std::scoped_lock watch_lock{watch_guard};
        for (const auto& [device_page, physical] : joined) {
            const u32 base = compressed_device_addr[physical].load(std::memory_order_relaxed);
            if ((base >> MULTI_FLAG_BITS) == 0) {
                continue; // unmapped again meanwhile
            }
            u32 sharers = 0;
            impl->multi_dev_address.ForEachValue(base & MULTI_MASK, [&](u32 page) {
                sharers += cached_pages->at(page >> subentries_shift)
                                       .Count(page)
                                       .load(std::memory_order_relaxed) != 0
                               ? 1
                               : 0;
                return true;
            });
            impl->counted_sharers.GetAndFault(physical) = sharers;
        }
        ForEachCpuRun(
            first, count,
            [&](size_t page) {
                return (cached_pages->at(page >> subentries_shift)
                                .Count(page)
                                .load(std::memory_order_relaxed) != 0 ||
                        OtherDevicePageCounted(page)) &&
                       BacksCpuPage(page);
            },
            [&](Memory::Memory* process_memory, VAddr vaddr, size_t size) {
                Traits::DeviceMethods::MarkRegionCaching(process_memory, vaddr, size, true);
                changed = true;
            });
    }
    if (mem_change) {
        VideoCommon::Nx2FastDraw::EndMemoryChange(changed);
    }
}

template <typename Traits>
void DeviceMemoryManager<Traits>::Unmap(DAddr address, size_t size) {
    size_t start_page_d = address >> Memory::LICHII_PAGEBITS;
    size_t num_pages = Common::AlignUp(size, Memory::LICHII_PAGESIZE) >> Memory::LICHII_PAGEBITS;
    device_inter->InvalidateRegion(address, size);
    while (deferred_cached_updates.load(std::memory_order_acquire) != 0) {
        std::this_thread::yield();
    }
    const Common::ScopedRangeLock own_lock{counter_guard, address,
                                           num_pages << Memory::LICHII_PAGEBITS};
    std::scoped_lock watch_lock{watch_guard};
    // Pages still counted stay so (a cache drops its count when it is done with the range), but no
    // longer have a CPU page to watch. The next Map here watches the new one. A CPU page that got
    // other memory since is left alone: the mark there now may be another range's.
    {
        const bool mem_change = VideoCommon::Nx2FastDraw::TryBeginMemoryChange();
        bool changed = false;
        ForEachCpuRun(
            start_page_d, num_pages,
            [&](size_t page) {
                return cached_pages->at(page >> subentries_shift)
                               .Count(page)
                               .load(std::memory_order_relaxed) != 0 &&
                       !OtherDevicePageCounted(page) && BacksCpuPage(page);
            },
            [&](Memory::Memory* process_memory, VAddr vaddr, size_t bytes) {
                Traits::DeviceMethods::MarkRegionCaching(process_memory, vaddr, bytes, false);
                changed = true;
            });
        if (mem_change) {
            VideoCommon::Nx2FastDraw::EndMemoryChange(changed);
        }
    }
    std::scoped_lock lk(kept_mutex, mapping_guard);
    if (!kept_pages.empty()) {
        for (size_t i = 0; i < num_pages; i++) {
            kept_pages.erase(start_page_d + i);
        }
        kept_count.store(kept_pages.size(), std::memory_order_release);
    }

    tracked_entries.CommitRegion(start_page_d, start_page_d + num_pages); // should already be committed, but just in case
    CutContinuityAt(start_page_d);
    for (size_t i = 0; i < num_pages; i++) {
        auto& entry = tracked_entries.GetUnchecked(start_page_d + i);
        auto phys_addr = entry.compressed_physical_ptr;
        entry.compressed_physical_ptr = 0;
        entry.cpu_backing_address = 0;
        entry.continuity_tracker = 0;
        mapping_asid_plus1.GetAndFault(start_page_d + i).store(0, std::memory_order_release);
        if (phys_addr != 0) [[likely]] {
            auto& device_entry = compressed_device_addr.GetAndFault(phys_addr - 1U);
            const u32 base_dev = device_entry.load(std::memory_order_relaxed);
            if ((base_dev >> MULTI_FLAG_BITS) == 0) [[likely]] {
                device_entry.store(0, std::memory_order_release);
                continue;
            }
            const size_t page = start_page_d + i;
            if (cached_pages->at(page >> subentries_shift)
                    .Count(page)
                    .load(std::memory_order_relaxed) != 0) {
                --impl->counted_sharers.GetAndFault(phys_addr - 1U);
            }
            const auto [more_entries, new_start] = impl->multi_dev_address.Unregister(
                static_cast<u32>(page), base_dev & MULTI_MASK);
            device_entry.store(more_entries ? new_start | MULTI_FLAG
                                            : impl->multi_dev_address.ReleaseEntry(new_start),
                               std::memory_order_release);
        }
    }
    translation_generation.fetch_add(1, std::memory_order_release);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::CutContinuityAt(size_t page) {
    // Runs counted from the pages before `page` end there: the pages from `page` on are being
    // mapped again or unmapped. A run is counted down page by page (TrackContinuityImpl), so the
    // first page whose run already ends before `page` ends the walk.
    for (size_t index = page; index-- > 0;) {
        const size_t last_count = page - 1 - index;
        if (tracked_entries[index].continuity_tracker <= last_count) {
            break;
        }
        tracked_entries.GetUnchecked(index).continuity_tracker = static_cast<u32>(last_count);
    }
}

template <typename Traits>
void DeviceMemoryManager<Traits>::TrackContinuityImpl(DAddr address, VAddr virtual_address,
                                                      size_t size, Asid asid) {
    Core::Memory::Memory* process_memory = registered_processes[asid.id];
    size_t start_page_d = address >> Memory::LICHII_PAGEBITS;
    size_t num_pages = Common::AlignUp(size, Memory::LICHII_PAGESIZE) >> Memory::LICHII_PAGEBITS;
    uintptr_t last_ptr = 0;
    size_t page_count = 1;

    tracked_entries.CommitRegion(start_page_d, start_page_d + num_pages);
    for (size_t i = num_pages; i > 0; i--) {
        size_t index = i - 1;
        const VAddr new_vaddress = virtual_address + index * Memory::LICHII_PAGESIZE;
        const uintptr_t new_ptr = reinterpret_cast<uintptr_t>(
            process_memory->GetPointerSilent(Common::ProcessAddress(new_vaddress)));
        if (new_ptr + page_size == last_ptr) {
            page_count++;
        } else {
            page_count = 1;
        }
        last_ptr = new_ptr;
        tracked_entries.GetUnchecked(start_page_d + index).continuity_tracker = static_cast<u32>(page_count) - 1;
    }
}
template <typename Traits>
u8* DeviceMemoryManager<Traits>::GetSpan(const DAddr src_addr, const std::size_t size) {
    size_t page_index = src_addr >> page_bits;
    size_t subbits = src_addr & page_mask;
    if ((static_cast<size_t>(tracked_entries[page_index].continuity_tracker+1) << page_bits) >= size + subbits) {
        return GetPointer<u8>(src_addr);
    }
    return nullptr;
}

template <typename Traits>
const u8* DeviceMemoryManager<Traits>::GetSpan(const DAddr src_addr, const std::size_t size) const {
    size_t page_index = src_addr >> page_bits;
    size_t subbits = src_addr & page_mask;
    if ((static_cast<size_t>(tracked_entries[page_index].continuity_tracker+1) << page_bits) >= size + subbits) {
        return GetPointer<u8>(src_addr);
    }
    return nullptr;
}

template <typename Traits>
void DeviceMemoryManager<Traits>::InnerGatherDeviceAddresses(Common::ScratchBuffer<u32>& buffer,
                                                             PAddr address) {
    size_t phys_addr = address >> page_bits;
    std::scoped_lock lk(mapping_guard);
    const u32 backing = compressed_device_addr[phys_addr].load(std::memory_order_relaxed);
    if ((backing >> MULTI_FLAG_BITS) != 0) {
        impl->multi_dev_address.GatherValues(backing & MULTI_MASK, buffer);
        return;
    }
    buffer.resize(1);
    buffer[0] = backing;
}

template <typename Traits>
template <typename T>
T* DeviceMemoryManager<Traits>::GetPointer(DAddr address) {
    const size_t index = address >> Memory::LICHII_PAGEBITS;
    const size_t offset = address & Memory::LICHII_PAGEMASK;
    auto phys_addr = tracked_entries[index].compressed_physical_ptr;
    if (phys_addr == 0) [[unlikely]]
        return nullptr;
    return GetPointerFromRaw<T>((PAddr(phys_addr - 1) << Memory::LICHII_PAGEBITS) + offset);
}

template <typename Traits>
template <typename T>
const T* DeviceMemoryManager<Traits>::GetPointer(DAddr address) const {
    const size_t index = address >> Memory::LICHII_PAGEBITS;
    const size_t offset = address & Memory::LICHII_PAGEMASK;
    auto phys_addr = tracked_entries[index].compressed_physical_ptr;
    if (phys_addr == 0)
        return nullptr;
    return GetPointerFromRaw<T>((PAddr(phys_addr - 1) << Memory::LICHII_PAGEBITS) + offset);
}

template <typename Traits>
template <typename T>
void DeviceMemoryManager<Traits>::Write(DAddr address, T value) {
    Common::WritePagedScalar(address, value, [&](DAddr page_address) {
        return page_address < device_as_size ? GetPointer<u8>(page_address) : nullptr;
    });
}

template <typename Traits>
template <typename T>
T DeviceMemoryManager<Traits>::Read(DAddr address) const {
    return Common::ReadPagedScalar<T>(address, [&](DAddr page_address) {
        return page_address < device_as_size ? GetPointer<u8>(page_address) : nullptr;
    });
}

template <typename Traits>
void DeviceMemoryManager<Traits>::KeepWrites(DAddr address, size_t size) {
    const size_t first = address >> Memory::LICHII_PAGEBITS;
    const size_t last = (address + size - 1) >> Memory::LICHII_PAGEBITS;
    std::scoped_lock lk(kept_mutex);
    for (size_t page = first; page <= last; ++page) {
        if (tracked_entries[page].compressed_physical_ptr == 0) {
            kept_pages.try_emplace(page);
        }
    }
    kept_count.store(kept_pages.size(), std::memory_order_release);
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::ReadKept(DAddr address, void* dest_pointer, size_t size) {
    if (kept_count.load(std::memory_order_acquire) == 0) [[likely]] {
        return false;
    }
    std::scoped_lock lk(kept_mutex);
    bool handled = false;
    auto* dest = static_cast<u8*>(dest_pointer);
    while (size != 0) {
        const size_t page = address >> Memory::LICHII_PAGEBITS;
        const size_t offset = address & Memory::LICHII_PAGEMASK;
        const size_t amount = (std::min<size_t>)(Memory::LICHII_PAGESIZE - offset, size);
        if (const auto phys = tracked_entries[page].compressed_physical_ptr; phys != 0) {
            handled = true; // mapped since the caller looked
            std::memcpy(dest, GetPointerFromRaw<u8>((PAddr(phys - 1) << Memory::LICHII_PAGEBITS) + offset),
                        amount);
        } else if (const auto kept = kept_pages.find(page); kept != kept_pages.end()) {
            handled = true;
            if (kept->second) {
                std::memcpy(dest, kept->second->data() + offset, amount);
            } else {
                std::memset(dest, 0, amount);
            }
        } else {
            std::memset(dest, 0, amount);
        }
        address += amount;
        dest += amount;
        size -= amount;
    }
    return handled;
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::WriteKept(DAddr address, const void* src_pointer, size_t size) {
    if (kept_count.load(std::memory_order_acquire) == 0) [[likely]] {
        return false;
    }
    std::scoped_lock lk(kept_mutex);
    bool handled = false;
    const auto* src = static_cast<const u8*>(src_pointer);
    while (size != 0) {
        const size_t page = address >> Memory::LICHII_PAGEBITS;
        const size_t offset = address & Memory::LICHII_PAGEMASK;
        const size_t amount = (std::min<size_t>)(Memory::LICHII_PAGESIZE - offset, size);
        if (const auto phys = tracked_entries[page].compressed_physical_ptr; phys != 0) {
            handled = true;
            std::memcpy(GetPointerFromRaw<u8>((PAddr(phys - 1) << Memory::LICHII_PAGEBITS) + offset), src,
                        amount);
        } else if (const auto kept = kept_pages.find(page); kept != kept_pages.end()) {
            handled = true;
            if (!kept->second) {
                kept->second = std::make_unique<KeptPage>();
            }
            std::memcpy(kept->second->data() + offset, src, amount);
        }
        address += amount;
        src += amount;
        size -= amount;
    }
    return handled;
}

template <typename Traits>
void DeviceMemoryManager<Traits>::WalkBlock(DAddr addr, std::size_t size, auto on_unmapped, auto on_memory, auto increment) {
    std::size_t remaining_size = size;
    std::size_t page_index = addr >> Memory::LICHII_PAGEBITS;
    std::size_t page_offset = addr & Memory::LICHII_PAGEMASK;
    while (remaining_size) {
        const auto phys_addr = tracked_entries[page_index].compressed_physical_ptr;
        // An unmapped page says nothing about the pages after it: its run cannot be trusted, so
        // only this page is handed to on_unmapped before the walk moves on.
        const size_t next_pages =
            phys_addr == 0 ? 1 : std::size_t(tracked_entries[page_index].continuity_tracker + 1);
        const std::size_t copy_amount = (std::min)((next_pages << Memory::LICHII_PAGEBITS) - page_offset, remaining_size);
        if (phys_addr == 0) {
            const auto current_vaddr = u64((page_index << Memory::LICHII_PAGEBITS) + page_offset);
            on_unmapped(copy_amount, current_vaddr);
        } else {
            auto* mem_ptr = GetPointerFromRaw<u8>((PAddr(phys_addr - 1) << Memory::LICHII_PAGEBITS) + page_offset);
            on_memory(copy_amount, mem_ptr);
        }
        page_index += next_pages;
        page_offset = 0;
        increment(copy_amount);
        remaining_size -= copy_amount;
    }
}

template <typename Traits>
void DeviceMemoryManager<Traits>::ReadBlock(DAddr address, void* dest_pointer, size_t size,
                                            std::source_location caller) {
    if (size == 0) {
        return;
    }
    device_inter->FlushRegion(address, size);
    const std::size_t page_offset = address & Memory::LICHII_PAGEMASK;
    if (size <= Memory::LICHII_PAGESIZE - page_offset) {
        const DAddr guest_page = address & ~static_cast<DAddr>(Memory::LICHII_PAGEMASK);
        TranslationCache& cache = Translations();
        for (const TranslationEntry& entry : cache.slots) {
            if (entry.guest_page == guest_page && entry.host_ptr != nullptr) {
                std::memcpy(dest_pointer, entry.host_ptr + page_offset, size);
                return;
            }
        }

        const std::size_t page_index = address >> Memory::LICHII_PAGEBITS;
        const auto phys_addr = tracked_entries[page_index].compressed_physical_ptr;
        if (phys_addr != 0) {
            auto* const mem_ptr = GetPointerFromRaw<u8>((PAddr(phys_addr - 1) << Memory::LICHII_PAGEBITS));
            cache.slots[cache.cursor] = TranslationEntry{.guest_page = guest_page, .host_ptr = mem_ptr};
            cache.cursor = (cache.cursor + 1) & 3U;
            std::memcpy(dest_pointer, mem_ptr + page_offset, size);
            return;
        }
    } else if (const u8* const span = GetSpan(address, size); span != nullptr) {
        std::memcpy(dest_pointer, span, size);
        return;
    }
    DAddr first_unmapped = 0;
    size_t unmapped_bytes = 0;
    WalkBlock(
        address, size,
        [&](size_t copy_amount, DAddr current_vaddr) {
            if (ReadKept(current_vaddr, dest_pointer, copy_amount)) {
                return;
            }
            if (unmapped_bytes == 0) {
                first_unmapped = current_vaddr;
            }
            unmapped_bytes += copy_amount;
            std::memset(dest_pointer, 0, copy_amount);
        },
        [&](size_t copy_amount, const u8* const src_ptr) {
            std::memcpy(dest_pointer, src_ptr, copy_amount);
        },
        [&](const std::size_t copy_amount) {
            dest_pointer = static_cast<u8*>(dest_pointer) + copy_amount;
        });
    if (unmapped_bytes != 0) {
        ReportUnmappedRead(first_unmapped, address, size, unmapped_bytes,
                           MappingProvenanceForDiagnostics(first_unmapped),
                           LiveProcessCountForDiagnostics(), caller);
    }
}

template <typename Traits>
void DeviceMemoryManager<Traits>::WriteBlock(DAddr address, const void* src_pointer, size_t size) {
    if (size == 0) {
        return;
    }
    const std::size_t page_offset = address & Memory::LICHII_PAGEMASK;
    if (size <= Memory::LICHII_PAGESIZE - page_offset) {
        const DAddr guest_page = address & ~static_cast<DAddr>(Memory::LICHII_PAGEMASK);
        TranslationCache& cache = Translations();
        for (const TranslationEntry& entry : cache.slots) {
            if (entry.guest_page == guest_page && entry.host_ptr != nullptr) {
                std::memcpy(entry.host_ptr + page_offset, src_pointer, size);
                device_inter->InvalidateRegion(address, size);
                return;
            }
        }

        const std::size_t page_index = address >> Memory::LICHII_PAGEBITS;
        const auto phys_addr = tracked_entries[page_index].compressed_physical_ptr;
        if (phys_addr != 0) {
            auto* const mem_ptr = GetPointerFromRaw<u8>((PAddr(phys_addr - 1) << Memory::LICHII_PAGEBITS));
            cache.slots[cache.cursor] = TranslationEntry{.guest_page = guest_page, .host_ptr = mem_ptr};
            cache.cursor = (cache.cursor + 1) & 3U;
            std::memcpy(mem_ptr + page_offset, src_pointer, size);
            device_inter->InvalidateRegion(address, size);
            return;
        }
    } else if (u8* const span = GetSpan(address, size); span != nullptr) {
        std::memcpy(span, src_pointer, size);
        device_inter->InvalidateRegion(address, size);
        return;
    }
    WalkBlock(
        address, size,
        [&](size_t copy_amount, DAddr current_vaddr) {
            if (WriteKept(current_vaddr, src_pointer, copy_amount)) {
                return;
            }
            static std::atomic<u32> reported{};
            if (reported.fetch_add(1, std::memory_order_relaxed) < 16) {
                LOG_ERROR(
                    HW_Memory,
                    "Unmapped Device WriteBlock @ {:#016x} (start address = {:#016x}, size = {})",
                    current_vaddr, address, size);
            }
        },
        [&](size_t copy_amount, u8* const dst_ptr) {
            std::memcpy(dst_ptr, src_pointer, copy_amount);
        },
        [&](const std::size_t copy_amount) {
            src_pointer = static_cast<const u8*>(src_pointer) + copy_amount;
        });
    device_inter->InvalidateRegion(address, size);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::ReadBlockUnsafe(DAddr address, void* dest_pointer, size_t size,
                                                  std::source_location caller) {
    if (size == 0) {
        return;
    }
    const std::size_t page_offset = address & Memory::LICHII_PAGEMASK;
    if (size <= Memory::LICHII_PAGESIZE - page_offset) {
        const DAddr guest_page = address & ~static_cast<DAddr>(Memory::LICHII_PAGEMASK);
        TranslationCache& cache = Translations();
        for (const TranslationEntry& entry : cache.slots) {
            if (entry.guest_page == guest_page && entry.host_ptr != nullptr) {
                std::memcpy(dest_pointer, entry.host_ptr + page_offset, size);
                return;
            }
        }

        const std::size_t page_index = address >> Memory::LICHII_PAGEBITS;
        const auto phys_addr = tracked_entries[page_index].compressed_physical_ptr;
        if (phys_addr != 0) {
            auto* const mem_ptr = GetPointerFromRaw<u8>((PAddr(phys_addr - 1) << Memory::LICHII_PAGEBITS));
            cache.slots[cache.cursor] = TranslationEntry{.guest_page = guest_page, .host_ptr = mem_ptr};
            cache.cursor = (cache.cursor + 1) & 3U;
            std::memcpy(dest_pointer, mem_ptr + page_offset, size);
            return;
        }
    } else if (const u8* const span = GetSpan(address, size); span != nullptr) {
        std::memcpy(dest_pointer, span, size);
        return;
    }
    DAddr first_unmapped = 0;
    size_t unmapped_bytes = 0;
    WalkBlock(
        address, size,
        [&](size_t copy_amount, DAddr current_vaddr) {
            if (ReadKept(current_vaddr, dest_pointer, copy_amount)) {
                return;
            }
            if (unmapped_bytes == 0) {
                first_unmapped = current_vaddr;
            }
            unmapped_bytes += copy_amount;
            std::memset(dest_pointer, 0, copy_amount);
        },
        [&](size_t copy_amount, const u8* const src_ptr) {
            std::memcpy(dest_pointer, src_ptr, copy_amount);
        },
        [&](const std::size_t copy_amount) {
            dest_pointer = static_cast<u8*>(dest_pointer) + copy_amount;
        });
    if (unmapped_bytes != 0) {
        ReportUnmappedRead(first_unmapped, address, size, unmapped_bytes,
                           MappingProvenanceForDiagnostics(first_unmapped),
                           LiveProcessCountForDiagnostics(), caller);
    }
}

template <typename Traits>
void DeviceMemoryManager<Traits>::WriteBlockUnsafe(DAddr address, const void* src_pointer,
                                                   size_t size) {
    if (size == 0) {
        return;
    }
    const std::size_t page_offset = address & Memory::LICHII_PAGEMASK;
    if (size <= Memory::LICHII_PAGESIZE - page_offset) {
        const DAddr guest_page = address & ~static_cast<DAddr>(Memory::LICHII_PAGEMASK);
        TranslationCache& cache = Translations();
        for (const TranslationEntry& entry : cache.slots) {
            if (entry.guest_page == guest_page && entry.host_ptr != nullptr) {
                std::memcpy(entry.host_ptr + page_offset, src_pointer, size);
                return;
            }
        }

        const std::size_t page_index = address >> Memory::LICHII_PAGEBITS;
        const auto phys_addr = tracked_entries[page_index].compressed_physical_ptr;
        if (phys_addr != 0) {
            auto* const mem_ptr = GetPointerFromRaw<u8>((PAddr(phys_addr - 1) << Memory::LICHII_PAGEBITS));
            cache.slots[cache.cursor] = TranslationEntry{.guest_page = guest_page, .host_ptr = mem_ptr};
            cache.cursor = (cache.cursor + 1) & 3U;
            std::memcpy(mem_ptr + page_offset, src_pointer, size);
            return;
        }
    } else if (u8* const span = GetSpan(address, size); span != nullptr) {
        std::memcpy(span, src_pointer, size);
        return;
    }
    WalkBlock(
        address, size,
        [&](size_t copy_amount, DAddr current_vaddr) {
            if (WriteKept(current_vaddr, src_pointer, copy_amount)) {
                return;
            }
            static std::atomic<u32> reported{};
            if (reported.fetch_add(1, std::memory_order_relaxed) < 16) {
                LOG_ERROR(
                    HW_Memory,
                    "Unmapped Device WriteBlock @ {:#016x} (start address = {:#016x}, size = {})",
                    current_vaddr, address, size);
            }
        },
        [&](size_t copy_amount, u8* const dst_ptr) {
            std::memcpy(dst_ptr, src_pointer, copy_amount);
        },
        [&](const std::size_t copy_amount) {
            src_pointer = static_cast<const u8*>(src_pointer) + copy_amount;
        });
}

template <typename Traits>
Asid DeviceMemoryManager<Traits>::RegisterProcess(Memory::Memory* memory_device_inter) {
    std::scoped_lock lk{register_guard};
    size_t new_id{};
    if (!id_pool.empty()) {
        new_id = id_pool.front();
        id_pool.pop_front();
        registered_processes[new_id] = memory_device_inter;
    } else {
        registered_processes.emplace_back(memory_device_inter);
        new_id = registered_processes.size() - 1U;
    }
    live_process_count.fetch_add(1, std::memory_order_release);
    return Asid{new_id};
}

template <typename Traits>
void DeviceMemoryManager<Traits>::UnregisterProcess(Asid asid) {
    std::scoped_lock lk{register_guard};
    registered_processes[asid.id] = nullptr;
    id_pool.push_front(asid.id);
    live_process_count.fetch_sub(1, std::memory_order_release);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::UpdatePagesCachedCountNoLock(DAddr addr, size_t size, s32 delta) {
    const std::array<std::pair<DAddr, size_t>, 1> single{{{addr, size}}};
    UpdatePagesCachedRangesNoLock(single, delta);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::UpdatePagesCachedRangesNoLock(
    std::span<const std::pair<DAddr, size_t>> ranges, s32 delta) {
    if (ranges.empty()) {
        return;
    }
    const auto MarkRegionCaching = &DeviceMemoryManager<Traits>::DeviceMethods::MarkRegionCaching;
    const auto can_bridge_for = [](Memory::Memory* inter) noexcept -> bool {
        if constexpr (requires {
                          DeviceMemoryManager<Traits>::DeviceMethods::CanBridgeCachedProtection(
                              inter);
                      }) {
            return DeviceMemoryManager<Traits>::DeviceMethods::CanBridgeCachedProtection(inter);
        }
        return false;
    };

    // A page that starts or stops being watched counts as a change to memory for fast draws
    // (writes to unwatched pages tell no one), from before its count changes until its
    // protection does.
    bool watch_changed = false;
    const bool mem_change = VideoCommon::Nx2FastDraw::TryBeginMemoryChange();
    SCOPE_EXIT {
        if (mem_change) {
            VideoCommon::Nx2FastDraw::EndMemoryChange(watch_changed);
        }
    };
    std::atomic_thread_fence(std::memory_order_acquire);

    u64 uncache_begin = 0;
    u64 cache_begin = 0;
    u64 uncache_bytes = 0;
    u64 cache_bytes = 0;
    Asid asid{0};
    Memory::Memory* memory_device_inter = nullptr;
    bool can_bridge = false;
    bool have_state = false;
    size_t old_vpage = 0;
    size_t prev_page_end = 0;

    const auto release_pending = [&] {
        if (uncache_bytes > 0) {
            if (memory_device_inter != nullptr) {
                MarkRegionCaching(memory_device_inter, uncache_begin << Memory::LICHII_PAGEBITS,
                                  uncache_bytes, false);
            }
            uncache_bytes = 0;
        }
        if (cache_bytes > 0) {
            if (memory_device_inter != nullptr) {
                MarkRegionCaching(memory_device_inter, cache_begin << Memory::LICHII_PAGEBITS,
                                  cache_bytes, true);
            }
            cache_bytes = 0;
        }
    };

    // Taken at the first page with several device pages, until every mark is made (see the note at
    // watch_guard).
    std::unique_lock watch_lock{watch_guard, std::defer_lock};

    static constexpr size_t MaxBridgeGapPages = 16;

    for (const auto& [addr, size] : ranges) {
        const size_t page_end = Common::DivCeil(addr + size, Memory::LICHII_PAGESIZE);
        size_t page = addr >> Memory::LICHII_PAGEBITS;
        if (page >= page_end) {
            continue;
        }
        if (!have_state) {
            auto [init_asid, base_vaddress] = ExtractCPUBacking(page);
            asid = init_asid;
            memory_device_inter =
                asid.id < registered_processes.size() ? registered_processes[asid.id] : nullptr;
            can_bridge = delta > 0 && can_bridge_for(memory_device_inter);
            old_vpage = (base_vaddress >> Memory::LICHII_PAGEBITS) - 1;
            have_state = true;
        } else if (delta > 0 && cache_bytes > 0 && can_bridge && page > prev_page_end &&
                   page - prev_page_end <= MaxBridgeGapPages) {
            // Bridge small gaps of already-cached contiguous guest pages into one VirtualProtect.
            bool bridge_ok = true;
            size_t gap_vpage = old_vpage;
            for (size_t gp = prev_page_end; gp < page; ++gp) {
                const auto [gap_asid, gap_vaddr] = ExtractCPUBacking(gp);
                const size_t gv = gap_vaddr >> Memory::LICHII_PAGEBITS;
                if (gv == 0 || gap_asid.id != asid.id || gv != gap_vpage + 1 ||
                    cached_pages->at(gp >> subentries_shift).Count(gp).load(
                        std::memory_order_relaxed) == 0 ||
                    !BacksCpuPage(gp)) {
                    bridge_ok = false;
                    break;
                }
                gap_vpage = gv;
            }
            if (bridge_ok) {
                cache_bytes += (page - prev_page_end) * Memory::LICHII_PAGESIZE;
                old_vpage = gap_vpage;
            }
        }

        for (; page != page_end; ++page) {
            CounterAtomicType& count = cached_pages->at(page >> subentries_shift).Count(page);
            auto [asid_2, vpage] = ExtractCPUBacking(page);
            vpage >>= Memory::LICHII_PAGEBITS;

            if (vpage == 0) {
                // Counted all the same: a cache can let go of a range after its Unmap, and the
                // page may get its memory later.
                count.fetch_add(static_cast<CounterType>(delta), std::memory_order_release);
                release_pending();
                continue;
            }

            if (asid.id != asid_2.id) {
                release_pending();
                asid = asid_2;
                memory_device_inter = asid_2.id < registered_processes.size()
                                          ? registered_processes[asid_2.id]
                                          : nullptr;
                can_bridge = delta > 0 && can_bridge_for(memory_device_inter);
            }

            if (vpage != old_vpage + 1) {
                release_pending();
            }

            old_vpage = vpage;

            // counter_guard covers the page: only this thread changes its count.
            const CounterType marks_at = delta > 0 ? 0 : 1;
            const bool shared = count.load(std::memory_order_relaxed) == marks_at &&
                                HasOtherDevicePages(page);
            if (shared && !watch_lock.owns_lock()) {
                watch_lock.lock();
            }

            // Adds or subtracts 1, as count is a unsigned 8-bit value
            const CounterType new_count =
                static_cast<CounterType>(count.fetch_add(static_cast<CounterType>(delta),
                                                         std::memory_order_release) +
                                         static_cast<CounterType>(delta));
            if (shared) {
                impl->counted_sharers.GetAndFault(
                    tracked_entries[page].compressed_physical_ptr - 1U) += static_cast<u32>(delta);
            }

            // Assume delta is either -1 or 1
            watch_changed |= new_count == (delta > 0 ? 1 : 0);
            if (new_count == 0 && !(shared && OtherDevicePageCounted(page)) && BacksCpuPage(page)) {
                if (uncache_bytes == 0) {
                    uncache_begin = vpage;
                }
                uncache_bytes += Memory::LICHII_PAGESIZE;
            } else if (uncache_bytes > 0) {
                if (memory_device_inter != nullptr) {
                    MarkRegionCaching(memory_device_inter, uncache_begin << Memory::LICHII_PAGEBITS,
                                      uncache_bytes, false);
                }
                uncache_bytes = 0;
            }
            if (delta > 0 &&
                (new_count == 1 || (cache_bytes > 0 && can_bridge && new_count >= 1)) &&
                BacksCpuPage(page)) {
                if (cache_bytes == 0) {
                    cache_begin = vpage;
                }
                cache_bytes += Memory::LICHII_PAGESIZE;
            } else if (cache_bytes > 0) {
                if (memory_device_inter != nullptr) {
                    MarkRegionCaching(memory_device_inter, cache_begin << Memory::LICHII_PAGEBITS,
                                      cache_bytes, true);
                }
                cache_bytes = 0;
            }
        }
        prev_page_end = page_end;
    }
    release_pending();
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::IsRangeCached(DAddr addr, size_t size) const {
    const size_t page_end = Common::DivCeil(addr + size, Memory::LICHII_PAGESIZE);
    for (size_t page = addr >> Memory::LICHII_PAGEBITS; page != page_end; ++page) {
        if (cached_pages->at(page >> subentries_shift).Count(page).load(
                std::memory_order_acquire) == 0) {
            return false;
        }
    }
    return true;
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::IsAnyPageCached(DAddr addr, size_t size) const {
    const size_t page_end = Common::DivCeil(addr + size, Memory::LICHII_PAGESIZE);
    for (size_t page = addr >> Memory::LICHII_PAGEBITS; page < page_end; ++page) {
        if (cached_pages->at(page >> subentries_shift).Count(page).load(
                std::memory_order_acquire) != 0) {
            return true;
        }
    }
    return false;
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::IsRangeUnbackedZero(DAddr addr, size_t size) const {
    if (size == 0) {
        return true;
    }
    if (addr + size < addr) {
        return false;
    }
    const size_t start_page = addr >> Memory::LICHII_PAGEBITS;
    const size_t end_page = (addr + size - 1) >> Memory::LICHII_PAGEBITS;
    if (end_page >= tracked_entries.size()) {
        return false;
    }
    for (size_t page = start_page; page <= end_page; ++page) {
        if (tracked_entries[page].compressed_physical_ptr != 0) {
            return false;
        }
    }
    if (kept_count.load(std::memory_order_acquire) == 0) {
        return true;
    }
    std::scoped_lock lk(kept_mutex);
    for (size_t page = start_page; page <= end_page; ++page) {
        if (const auto it = kept_pages.find(page); it != kept_pages.end() && it->second) {
            return false;
        }
    }
    return true;
}

template <typename Traits>
bool DeviceMemoryManager<Traits>::CollectReadableHostSpans(
    DAddr addr, size_t size, std::vector<std::span<const u8>>& out) const {
    if (size == 0) {
        return true;
    }
    if (addr + size < addr) {
        return false;
    }
    const size_t end_page = (addr + size - 1) >> Memory::LICHII_PAGEBITS;
    if (end_page >= tracked_entries.size()) {
        return false;
    }
    const bool check_kept = kept_count.load(std::memory_order_acquire) != 0;
    size_t remaining = size;
    size_t page_index = addr >> Memory::LICHII_PAGEBITS;
    size_t page_offset = addr & Memory::LICHII_PAGEMASK;
    while (remaining != 0) {
        const TrackedEntry& entry = tracked_entries[page_index];
        const auto phys_addr = entry.compressed_physical_ptr;
        if (phys_addr == 0) {
            if (check_kept) {
                std::scoped_lock lk(kept_mutex);
                if (const auto it = kept_pages.find(page_index);
                    it != kept_pages.end() && it->second) {
                    return false;
                }
            }
            const size_t skip =
                (std::min<size_t>)(Memory::LICHII_PAGESIZE - page_offset, remaining);
            page_index += 1;
            page_offset = 0;
            remaining -= skip;
            continue;
        }
        const size_t run_pages = static_cast<size_t>(entry.continuity_tracker) + 1;
        const size_t run_bytes =
            (std::min)((run_pages << Memory::LICHII_PAGEBITS) - page_offset, remaining);
        const u8* const ptr =
            GetPointerFromRaw<u8>((PAddr(phys_addr - 1) << Memory::LICHII_PAGEBITS) + page_offset);
        if (!out.empty() && out.back().data() + out.back().size() == ptr) {
            out.back() = std::span<const u8>{out.back().data(), out.back().size() + run_bytes};
        } else {
            out.emplace_back(ptr, run_bytes);
        }
        page_index += run_pages;
        page_offset = 0;
        remaining -= run_bytes;
    }
    return true;
}

template <typename Traits>
void DeviceMemoryManager<Traits>::UpdatePagesCachedCount(DAddr addr, size_t size, s32 delta) {
    const DAddr lock_begin = Common::AlignDown(addr, Memory::LICHII_PAGESIZE);
    const DAddr lock_end = Common::AlignUp(addr + size, Memory::LICHII_PAGESIZE);
    Common::ScopedRangeLock lk(counter_guard, lock_begin, lock_end - lock_begin);
    UpdatePagesCachedCountNoLock(addr, size, delta);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::UpdatePagesCachedBatch(std::span<const std::pair<DAddr, size_t>> ranges, s32 delta) {
    if (ranges.empty()) {
        return;
    }
    // Runs already sorted with gaps between them (the buffer tracker's) are what the sort and
    // merge below would produce: use them as they are instead of two heap copies.
    const bool separated =
        std::ranges::adjacent_find(ranges, [](const auto& a, const auto& b) {
            return a.first > b.first || a.first + a.second >= b.first;
        }) == ranges.end();
    if (separated && !VideoCommon::Nx2Perf::Verify()) {
        const DAddr lock_begin = Common::AlignDown(ranges.front().first, Memory::LICHII_PAGESIZE);
        const DAddr lock_end =
            Common::AlignUp(ranges.back().first + ranges.back().second, Memory::LICHII_PAGESIZE);
        Common::ScopedRangeLock lk(counter_guard, lock_begin,
                                   static_cast<size_t>(lock_end - lock_begin));
        UpdatePagesCachedRangesNoLock(ranges, delta);
        return;
    }
    // Make a local copy and sort by address
    std::vector<std::pair<DAddr, size_t>> tmp(ranges.begin(), ranges.end());
    std::sort(tmp.begin(), tmp.end(), [](const auto& a, const auto& b) { return a.first < b.first; });

    // Coalesce adjacent/overlapping ranges
    std::vector<std::pair<DAddr, size_t>> coalesced;
    DAddr cur_addr = tmp[0].first;
    size_t cur_size = tmp[0].second;
    for (size_t i = 1; i < tmp.size(); ++i) {
        DAddr next_addr = tmp[i].first;
        size_t next_size = tmp[i].second;
        if (cur_addr + cur_size >= next_addr) {
            // overlapping or contiguous
            const DAddr end = std::max(cur_addr + cur_size, next_addr + next_size);
            cur_size = end - cur_addr;
        } else {
            coalesced.emplace_back(cur_addr, cur_size);
            cur_addr = next_addr;
            cur_size = next_size;
        }
    }
    coalesced.emplace_back(cur_addr, cur_size);
    if (separated) {
        static std::atomic<u32> logged{};
        if (!std::ranges::equal(ranges, coalesced) &&
            logged.fetch_add(1, std::memory_order_relaxed) < 64) {
            LOG_ERROR(HW_GPU, "Nx2Perf texture-writes: cached page runs from {:#x} merged differently",
                      coalesced.front().first);
        }
    }

    const DAddr lock_begin = Common::AlignDown(coalesced.front().first, Memory::LICHII_PAGESIZE);
    const DAddr lock_end =
        Common::AlignUp(coalesced.back().first + coalesced.back().second, Memory::LICHII_PAGESIZE);
    Common::ScopedRangeLock lk(counter_guard, lock_begin,
                               static_cast<size_t>(lock_end - lock_begin));
    UpdatePagesCachedRangesNoLock(coalesced, delta);
}

template <typename Traits>
void DeviceMemoryManager<Traits>::ArmReadTraps(DAddr addr, size_t size) {
    const auto MarkRegionReadTrap = &DeviceMemoryManager<Traits>::DeviceMethods::MarkRegionReadTrap;
    Memory::Memory* run_inter = nullptr;
    u64 run_begin = 0;
    u64 run_pages = 0;
    const auto release_run = [&] {
        if (run_pages > 0 && run_inter != nullptr) {
            MarkRegionReadTrap(run_inter, run_begin << Memory::LICHII_PAGEBITS,
                               run_pages << Memory::LICHII_PAGEBITS);
        }
        run_pages = 0;
    };
    const size_t page_end = Common::DivCeil(addr + size, Memory::LICHII_PAGESIZE);
    for (size_t page = addr >> Memory::LICHII_PAGEBITS; page != page_end; ++page) {
        auto [asid, vaddr] = ExtractCPUBacking(page);
        const u64 vpage = vaddr >> Memory::LICHII_PAGEBITS;
        if (vpage == 0) {
            release_run();
            continue;
        }
        auto* const inter = registered_processes[asid.id];
        if (inter != run_inter || vpage != run_begin + run_pages) {
            release_run();
            run_inter = inter;
            run_begin = vpage;
        }
        ++run_pages;
    }
    release_run();
}

} // namespace Core
