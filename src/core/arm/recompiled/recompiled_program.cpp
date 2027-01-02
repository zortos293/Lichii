// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <map>
#include <mutex>
#include <ranges>
#include <set>
#include <thread>

#include <fmt/format.h>
#include <immintrin.h>
#ifndef _WIN32
#include <sys/mman.h>
#endif

#include "common/cityhash.h"
#include "common/fs/file.h"
#include "common/fs/fs.h"
#include "common/fs/path_util.h"
#include "common/logging.h"
#include "common/page_table.h"
#include "common/thread.h"
#include "core/arm/recompiled/recompiled_program.h"
#include "core/hle/kernel/k_process.h"
#include "core/memory.h"
#include "recompiler/compiler.h"
#include "recompiler/fault.h"
#include "recompiler/image.h"
#include "recompiler/program.h"
#include "recompiler/usage.h"

namespace Core {
namespace {

/// Changes with anything that changes what is built.
constexpr u32 BuildVersion = 8;
/// Functions built together: more of them make better code, fewer use the cores better.
constexpr size_t UnitSize = 400;
/// A function that touched watched pages this often is built again with a check.
constexpr u32 RefusedLimit = 32;

__attribute__((sysv_abi)) void NoCode(Recompiler::GuestState*, u32) {}

/// The guest's rounding doesn't hold for what runs in here.
class HostRounding {
public:
    HostRounding() : guest{_mm_getcsr()} {
        _mm_setcsr(0x1F80);
    }
    ~HostRounding() {
        _mm_setcsr(guest);
    }

private:
    u32 guest;
};

__attribute__((sysv_abi)) void ReadWatched(Recompiler::GuestState* state, u64 address, u32 size, void* to) {
    const HostRounding rounding;
    auto& memory = *static_cast<Memory::Memory*>(state->host);
    const auto read = [&](auto value) { std::memcpy(to, &value, sizeof(value)); };
    switch (size) {
    case 1: return read(memory.Read8(address));
    case 2: return read(memory.Read16(address));
    case 4: return read(memory.Read32(address));
    case 8: return read(memory.Read64(address));
    default: return read(memory.Read128(address));
    }
}

__attribute__((sysv_abi)) void WriteWatched(Recompiler::GuestState* state, u64 address, u32 size, const void* from) {
    const HostRounding rounding;
    auto& memory = *static_cast<Memory::Memory*>(state->host);
    if (size == 16) {
        u128 value;
        std::memcpy(&value, from, 16);
        memory.Write128Core(address, value, state->core);
    } else {
        u64 value{};
        std::memcpy(&value, from, size);
        memory.WriteCore(address, value, size, state->core);
    }
    std::atomic_thread_fence(std::memory_order_seq_cst);
}

__attribute__((sysv_abi)) void OpenWatched(Recompiler::GuestState* state, u64 address) {
    const HostRounding rounding;
    auto& memory = *static_cast<Memory::Memory*>(state->host);
    memory.OpenTrackedPage(state->memory + address, true);
}

constexpr Recompiler::WatchedMemory Watched{&ReadWatched, &WriteWatched, &OpenWatched};

/// LICHII_RECOMPILE_EMULATE=<module>:<from>-<to>,... leaves the functions that start at these offsets
/// (hexadecimal) to emulation, to find the one that is built wrongly.
std::function<bool(u32)> EmulatedFunctions(std::string_view module) {
    const char* value = std::getenv("LICHII_RECOMPILE_EMULATE");
    std::vector<std::pair<u32, u32>> ranges;
    for (std::string_view rest = value ? value : ""; !rest.empty();) {
        const std::string one{rest.substr(0, rest.find(','))};
        rest.remove_prefix(std::min(rest.size(), one.size() + 1));
        const size_t colon = one.find(':');
        u32 from{};
        u32 to{};
        if (colon != one.npos && one.substr(0, colon) == module &&
            std::sscanf(one.c_str() + colon + 1, "%x-%x", &from, &to) == 2) {
            ranges.emplace_back(from, to);
        }
    }
    if (ranges.empty()) {
        return {};
    }
    return [ranges](u32 at) {
        return std::ranges::any_of(ranges, [&](const auto& range) { return at >= range.first && at < range.second; });
    };
}

void SaveObjects(const std::filesystem::path& folder, std::string_view name,
                 std::span<const std::vector<u8>> objects) {
    if (!Common::FS::CreateDirs(folder)) {
        return;
    }
    Common::FS::IOFile file{folder / "building", Common::FS::FileAccessMode::Write, Common::FS::FileType::BinaryFile};
    bool written = file.IsOpen();
    for (const auto& object : objects) {
        const u64 length = object.size();
        written = written && file.WriteObject(length) && file.WriteSpan<u8>(object) == object.size();
    }
    file.Close();
    std::error_code error;
    if (written) {
        std::filesystem::rename(folder / "building", folder / name, error);
    }
}

std::vector<std::vector<u8>> BuildModule(const Recompiler::Module& module, const std::filesystem::path& folder) {
    using Clock = std::chrono::steady_clock;
    const auto start = Clock::now();
    const auto seconds = [&] { return std::chrono::duration<double>(Clock::now() - start).count(); };
    const Recompiler::Program program = Recompiler::FindFunctions(module);
    const Recompiler::ProgramUsage usage = Recompiler::FindUsage(module, program);
    const double found = seconds();
    const size_t count = program.functions.size();
    const size_t units = (count + UnitSize - 1) / UnitSize;
    std::vector<std::vector<u8>> objects(units);
    std::atomic<size_t> next{};
    std::atomic<size_t> finished{};
    std::atomic<u32> failed{};
    std::map<std::string, u32> emulated;
    std::mutex mutex;
    std::set<u32> enterable = program.taken;
    std::vector<std::pair<u32, u32>> resumes;
    {
        std::vector<std::jthread> workers;
        const u32 cores = std::max(1u, std::thread::hardware_concurrency());
        for (u32 i = 0; i < cores; ++i) {
            workers.emplace_back([&] {
                for (size_t unit; (unit = next.fetch_add(1)) < units;) {
                    std::vector<const Recompiler::Function*> functions;
                    for (size_t at = unit * UnitSize; at < std::min(count, (unit + 1) * UnitSize); ++at) {
                        functions.push_back(&program.functions[at]);
                    }
                    auto built = Recompiler::Compile(module, program, usage, functions);
                    if (!built.error.empty()) {
                        LOG_ERROR(Core_ARM, "Recompiler: part {} of {}: {}", unit, module.name, built.error);
                        ++failed;
                    }
                    objects[unit] = std::move(built.object);
                    if (const size_t done = finished.fetch_add(1) + 1; done * 10 / units != (done - 1) * 10 / units) {
                        LOG_INFO(Core_ARM, "Recompiler: {}: {} of {} parts after {:.0f} s", module.name, done, units,
                                 seconds());
                    }
                    std::scoped_lock lock{mutex};
                    for (const auto& [what, times] : built.emulated) {
                        emulated[what] += times;
                    }
                    resumes.insert(resumes.end(), built.resumes.begin(), built.resumes.end());
                    // Emulation would be sent back to these without end
                    for (const u32 entry : built.unstarted) {
                        enterable.erase(entry);
                    }
                }
            });
        }
    }
    size_t size = 0;
    for (const auto& object : objects) {
        size += object.size();
    }
    u32 left = 0;
    for (const auto& [what, times] : emulated) {
        left += times;
        LOG_DEBUG(Core_ARM, "Recompiler: {}: {} x {}", module.name, times, what);
    }
    LOG_INFO(Core_ARM,
             "Recompiler: {}: {} functions in {} bytes of code, {} instructions left to emulation, "
             "{} bytes built, {:.1f} s ({:.1f} s to find them), {} parts failed",
             module.name, count, module.text_end - module.text_begin, left, size, seconds(),
             found, failed.load());
    if (failed != 0) {
        return {};
    }
    // After the objects: where the code may be entered from outside, and the function that is there
    for (const u32 entry : enterable) {
        resumes.emplace_back(entry, entry);
    }
    std::ranges::sort(resumes);
    std::vector<u8> index(resumes.size() * 8);
    size_t at = 0;
    for (const auto& [place, entry] : resumes) {
        std::memcpy(index.data() + at, &place, 4);
        std::memcpy(index.data() + at + 4, &entry, 4);
        at += 8;
    }
    objects.push_back(std::move(index));
    SaveObjects(folder, "code", objects);
    return objects;
}

std::vector<std::vector<u8>> LoadObjects(const std::filesystem::path& path) {
    Common::FS::IOFile file{path, Common::FS::FileAccessMode::Read, Common::FS::FileType::BinaryFile};
    std::vector<std::vector<u8>> objects;
    for (u64 length{}; file.IsOpen() && file.ReadObject(length);) {
        if (length > file.GetSize()) {
            return {};
        }
        auto& object = objects.emplace_back(length);
        if (file.ReadSpan<u8>(object) != length) {
            return {};
        }
    }
    return objects;
}

} // Anonymous namespace

RecompiledProgram::RecompiledProgram(Kernel::KProcess& process_) : process{process_} {}

RecompiledProgram::~RecompiledProgram() = default;

bool RecompiledProgram::Wanted() {
    const char* value = std::getenv("LICHII_RECOMPILE");
    return value != nullptr && value[0] == '1';
}

void RecompiledProgram::AddModule(std::string_view name, u64 base, std::vector<u8> image, u64 text_offset,
                                  u64 text_size) {
    Module& module = modules.emplace_back();
    module.name = name;
    module.base = base;
    module.image = std::move(image);
    module.text_offset = text_offset;
    module.text_size = text_size;
}

void RecompiledProgram::Prepare() {
    memory = reinterpret_cast<u64>(process.GetPageTable().GetBasePageTable().GetImpl().fastmem_arena);
    if (memory == 0 || modules.empty()) {
        LOG_WARNING(Core_ARM, "Recompiler: not used, there is no direct guest memory");
        return;
    }
    process.GetMemory().AllowPageOpening();
    u64 end = 0;
    code_begin = ~u64{0};
    for (const Module& module : modules) {
        code_begin = std::min(code_begin, module.base + module.text_offset);
        end = std::max(end, module.base + module.text_offset + module.text_size);
    }
    code_begin -= 4;
    table.assign((end - code_begin) / 4, &NoCode);
    resumes.assign(table.size(), 0);
    resumed.assign(1, &NoCode);
    if (const char* value = std::getenv("LICHII_RECOMPILE_STATS"); value != nullptr && value[0] == '1') {
        stops = std::make_unique<Stop[]>(table.size());
    }
    for (Module& module : modules) {
        module.source = std::make_unique<Recompiler::Module>();
        Recompiler::Module& source = *module.source;
        source.name = module.name;
        source.image = module.image;
        source.text_begin = static_cast<u32>(module.text_offset);
        source.text_end = static_cast<u32>(module.text_offset + (module.text_size & ~u64{3}));
        Recompiler::ReadTables(source);
        const auto key = Common::CityHash128(reinterpret_cast<const char*>(module.image.data()), module.image.size());
        module.folder = Common::FS::GetEdenPath(Common::FS::EdenPath::CacheDir) / "recompiled" /
                        fmt::format("{:016x}", process.GetProgramId()) /
                        fmt::format("{}-{:016x}{:016x}-{}", module.name, key[0], key[1], BuildVersion);
        auto objects = LoadObjects(module.folder / "code");
        if (objects.empty()) {
            objects = BuildModule(source, module.folder);
        }
        if (objects.empty()) {
            continue;
        }
        const std::vector<u8> index = std::move(objects.back());
        objects.pop_back();
        const std::vector<std::span<const u8>> parts(objects.begin(), objects.end());
        auto code = std::make_unique<Recompiler::Image>(parts, module.base, EmulatedFunctions(module.name));
        if (!code->Error().empty()) {
            LOG_ERROR(Core_ARM, "Recompiler: {} can't be loaded: {}", module.name, code->Error());
            continue;
        }
        u32 entries = 0;
        u32 inside = 0;
        for (size_t at = 0; at + 8 <= index.size(); at += 8) {
            u32 place{};
            u32 entry{};
            std::memcpy(&place, index.data() + at, 4);
            std::memcpy(&entry, index.data() + at + 4, 4);
            const auto function = code->Find(entry);
            if (!function) {
                continue;
            }
            module.places.emplace_back(place, entry);
            const u64 slot = (module.base + place - code_begin) / 4;
            if (place == entry) {
                table[slot] = function;
                ++entries;
            } else {
                resumes[slot] = static_cast<u32>(resumed.size());
                resumed.push_back(function);
                ++inside;
            }
        }
        module.code = std::move(code);
        WatchFaults(module, *module.code);
        LOG_INFO(Core_ARM, "Recompiler: {} at {:#x} uses built code, {} functions can be entered and go on at {} places",
                 module.name, module.base, entries, inside);
        while (UseChecked(module, LoadObjects(module.folder / fmt::format("checked-{}", module.checked.size())))) {
        }
    }
    checker = std::jthread{[this](std::stop_token stop) { BuildChecked(stop); }};
}

void RecompiledProgram::WatchFaults(Module& module, const Recompiler::Image& code) {
    module.faults.push_back(std::make_unique<Recompiler::FaultRange>(
        code.Memory(), [this, &module, &code](u64 address, std::optional<bool> write, u64 pc) {
            return OnFault(module, code, address, write, pc);
        }));
}

bool RecompiledProgram::OnFault(Module& module, const Recompiler::Image& code, u64 address,
                                std::optional<bool> write, u64 pc) {
    const u64 start = stops ? __rdtsc() : 0;
    const bool open = process.GetMemory().OpenTrackedPage(address, write) || OpenNothing(address);
    const u32 function = code.FunctionAt(pc).value_or(0);
    std::scoped_lock lock{faults_mutex};
    if (&code == module.code.get() && ++module.refused[function] == RefusedLimit) {
        module.wanted.push_back(function);
        faults_wanted.notify_one();
    }
    if (stops) {
        Fault& fault = fault_counts[{&module, function}];
        ++fault.times;
        fault.ticks += __rdtsc() - start;
        fault.pages.insert((address - memory) >> Core::Memory::LICHII_PAGEBITS);
    }
    return open;
}

bool RecompiledProgram::UseChecked(Module& module, std::span<const std::vector<u8>> objects) {
    if (objects.size() != 2) {
        return false;
    }
    const std::span<const u8> object{objects[0]};
    auto code = std::make_unique<Recompiler::Image>(std::span{&object, 1}, module.base,
                                                    std::function<bool(u32)>{}, module.code.get());
    if (!code->Error().empty()) {
        LOG_ERROR(Core_ARM, "Recompiler: {}: functions with a check can't be loaded: {}", module.name, code->Error());
        return false;
    }
    module.checked.push_back(std::move(code));
    const Recompiler::Image& checked = *module.checked.back();
    WatchFaults(module, checked);
    std::vector<u32> functions(objects[1].size() / 4);
    std::memcpy(functions.data(), objects[1].data(), functions.size() * 4);
    u32 replaced = 0;
    for (const u32 function : functions) {
        const auto start = checked.Find(function);
        replaced += start && module.code->Replace(function, start);
        std::scoped_lock lock{faults_mutex};
        module.refused[function] = RefusedLimit;
    }
    LOG_INFO(Core_ARM, "Recompiler: {}: {} of {} functions look for watched pages from now on", module.name, replaced,
             functions.size());
    return true;
}

void RecompiledProgram::BuildChecked(std::stop_token stop) {
    Common::SetCurrentThreadName("RecompileChecks");
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Low);
    while (!stop.stop_requested()) {
        {
            std::unique_lock lock{faults_mutex};
            faults_wanted.wait(lock, stop, [this] {
                return std::ranges::any_of(modules, [](const Module& module) { return !module.wanted.empty(); });
            });
            // More of them follow soon after the first
            faults_wanted.wait_for(lock, stop, std::chrono::seconds{2}, [] { return false; });
        }
        for (Module& module : modules) {
            std::vector<u32> wanted;
            {
                std::scoped_lock lock{faults_mutex};
                wanted.swap(module.wanted);
            }
            if (wanted.empty() || stop.stop_requested()) {
                continue;
            }
            auto built = Recompiler::CompileChecked(*module.source, module.code->Functions(), wanted);
            if (!built.error.empty()) {
                LOG_ERROR(Core_ARM, "Recompiler: {}: functions with a check: {}", module.name, built.error);
                continue;
            }
            // Each has to go on from everywhere the one it replaces does
            std::ranges::sort(built.resumes);
            std::ranges::sort(wanted);
            for (const auto& place : module.places) {
                if (place.first != place.second && std::ranges::binary_search(wanted, place.second) &&
                    !std::ranges::binary_search(built.resumes, place)) {
                    std::erase(wanted, place.second);
                }
            }
            std::vector<std::vector<u8>> objects(2);
            objects[0] = std::move(built.object);
            objects[1].resize(wanted.size() * 4);
            std::memcpy(objects[1].data(), wanted.data(), objects[1].size());
            const auto name = fmt::format("checked-{}", module.checked.size());
            if (UseChecked(module, objects)) {
                SaveObjects(module.folder, name, objects);
            }
        }
    }
}

bool RecompiledProgram::OpenNothing(u64 address) const {
    const u64 size = u64{1} << process.GetPageTable().GetBasePageTable().GetAddressSpaceWidth();
    if (address < memory || address - memory >= size) {
        return false;
    }
    static std::atomic<u32> count{};
    if (count.fetch_add(1) < 32) {
        LOG_ERROR(Core_ARM, "Recompiler: the game accesses {:#x}, where it has nothing", address - memory);
    }
#ifdef _WIN32
    return false;
#else
    void* const page = reinterpret_cast<void*>(address & ~u64{Core::Memory::LICHII_PAGEMASK});
    return mmap(page, Core::Memory::LICHII_PAGESIZE, PROT_READ | PROT_WRITE,
                MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED, -1, 0) == page;
#endif
}

void RecompiledProgram::Run(Recompiler::GuestState& state, std::size_t core) const {
    const auto& pages = std::as_const(process.GetPageTable().GetBasePageTable().GetImpl().entries);
    state.memory = memory;
    state.pages = reinterpret_cast<const u64*>(pages.data());
    state.page_mask = pages.size() - 1;
    state.watched = &Watched;
    state.host = &process.GetMemory();
    state.core = static_cast<u32>(core);
    state.code = table.data();
    state.code_begin = code_begin;
    state.code_count = table.size();
    state.exclusive_address = ~u64{0};
    const u32 host = _mm_getcsr();
    const u32 rounding = (state.fpcr >> 22) & 3; // Nearest, up, down, zero: x86 swaps up and down
    _mm_setcsr(0x1F80 | ((rounding & 1) << 14) | ((rounding & 2) << 12) | ((state.fpcr & (1u << 24)) ? 0x8040 : 0));
    state.system_call = 0;
    while (std::atomic_ref{state.halt}.load(std::memory_order_relaxed) == 0 && state.system_call == 0 &&
           Starts(state.pc)) {
        const u64 index = (state.pc - code_begin) / 4;
        if (const Recompiler::Code start = table[index]; start != &NoCode) {
            start(&state, 0);
        } else {
            resumed[resumes[index]](&state, 1);
        }
        state.pc &= ~Recompiler::StoppedMark;
    }
    _mm_setcsr(host);
}

void RecompiledProgram::CountBuilt(u64 ticks) {
    built_total.fetch_add(ticks, std::memory_order_relaxed);
}

void RecompiledProgram::CountEmulated(u64 stopped_at, u64 emulated_ticks) {
    const u64 index = (stopped_at - code_begin) / 4;
    Stop& stop = stops[index < table.size() ? index : 0];
    stop.times.fetch_add(1, std::memory_order_relaxed);
    stop.emulated_ticks.fetch_add(emulated_ticks, std::memory_order_relaxed);
    emulated_total.fetch_add(emulated_ticks, std::memory_order_relaxed);
    const u64 now = std::chrono::duration_cast<std::chrono::seconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count();
    u64 due = next_report.load(std::memory_order_relaxed);
    if (now < due || !next_report.compare_exchange_strong(due, now + 10) || due == 0) {
        return;
    }
    struct Row {
        size_t index;
        u32 times;
        u64 ticks;
    };
    std::vector<Row> rows;
    u64 times = 0;
    for (size_t i = 0; i < table.size(); ++i) {
        if (const u32 count = stops[i].times.exchange(0); count != 0) {
            rows.push_back({i, count, stops[i].emulated_ticks.exchange(0)});
            times += count;
        }
    }
    const double built = static_cast<double>(built_total.exchange(0));
    const double emulated = static_cast<double>(emulated_total.exchange(0));
    const double all = std::max(1.0, built + emulated);
    std::ranges::sort(rows, std::greater{}, &Row::ticks);
    std::string text;
    for (const Row& row : rows | std::views::take(40)) {
        const u64 address = code_begin + row.index * 4;
        std::string place = "outside";
        for (const Module& module : modules) {
            if (row.index != 0 && address >= module.base &&
                address < module.base + module.text_offset + module.text_size) {
                place = fmt::format("{}+{:x} {:08x}", module.name, address - module.base,
                                    process.GetMemory().Read32(address));
            }
        }
        text += fmt::format("\n  {:5.2f}% {:9} x {}", 100.0 * static_cast<double>(row.ticks) / all, row.times, place);
    }
    {
        std::scoped_lock lock{faults_mutex};
        std::vector<std::pair<std::pair<const Module*, u32>, Fault>> list(fault_counts.begin(), fault_counts.end());
        fault_counts.clear();
        std::ranges::sort(list, std::greater{}, [](const auto& one) { return one.second.times; });
        u64 faults = 0;
        u64 ticks = 0;
        std::string lines;
        for (const auto& [function, fault] : list) {
            faults += fault.times;
            ticks += fault.ticks;
        }
        for (const auto& [function, fault] : list | std::views::take(40)) {
            lines += fmt::format("\n  {:8} x {}+{:x}, {} pages, {:.2f}%", fault.times, function.first->name,
                                 function.second, fault.pages.size(), 100.0 * static_cast<double>(fault.ticks) / all);
        }
        LOG_INFO(Core_ARM, "Recompiler: {} accesses to watched pages from {} functions, {:.2f}% of the time:{}", faults,
                 list.size(), 100.0 * static_cast<double>(ticks) / all, lines);
    }
    LOG_INFO(Core_ARM, "Recompiler: {:.1f}% of the time in built code, {} stops at {} places. Emulated after:{}",
             100.0 * built / all, times, rows.size(), text);
}

void RecompiledProgram::Invalidate(u64 address, u64 size) {
    for (Module& module : modules) {
        if (!module.code || address >= module.base + module.text_offset + module.text_size ||
            address + size <= module.base + module.text_offset) {
            continue;
        }
        LOG_WARNING(Core_ARM, "Recompiler: the code of {} changed at {:#x}, it is emulated from now on",
                    module.name, address);
        const auto first = table.begin() + static_cast<s64>((module.base + module.text_offset - code_begin) / 4);
        std::fill_n(first, module.text_size / 4, &NoCode);
        std::fill_n(resumes.begin() + (first - table.begin()), module.text_size / 4, 0);
    }
}

} // namespace Core
