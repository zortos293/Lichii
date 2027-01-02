// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <condition_variable>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include "common/common_types.h"
#include "recompiler/guest_state.h"

namespace Kernel {
class KProcess;
}

namespace Recompiler {
class FaultRange;
class Image;
struct Module;
} // namespace Recompiler

namespace Core {

/// A game's code built for this PC, shared by the process's cores. Dynarmic runs everything else: it
/// finds an instruction of its own where a built function starts and hands over there.
class RecompiledProgram {
public:
    /// SVC with a number no system call has
    static constexpr u32 EnterSvc = 0xFEC0;
    static constexpr u32 EnterInstruction = 0xD4000001 | (EnterSvc << 5);

    explicit RecompiledProgram(Kernel::KProcess& process);
    ~RecompiledProgram();

    /// Whether this start was asked to use built code.
    static bool Wanted();

    void AddModule(std::string_view name, u64 base, std::vector<u8> image, u64 text_offset, u64 text_size);
    /// Loads the modules' code, and builds first what isn't on disk.
    void Prepare();

    bool Starts(u64 address) const {
        const u64 index = (address - code_begin) / 4;
        return index < table.size() && (table[index] != table[0] || resumes[index] != 0);
    }
    /// Runs until the guest is somewhere built code can't go on, makes a system call, or is asked to halt.
    void Run(Recompiler::GuestState& state, std::size_t core) const;
    /// The program's code changed: what was built from the old code isn't used any more.
    void Invalidate(u64 address, u64 size);

    /// LICHII_RECOMPILE_STATS=1 logs every ten seconds where built code stops and what that costs.
    bool Counts() const {
        return stops.get() != nullptr;
    }
    void CountBuilt(u64 ticks);
    void CountEmulated(u64 stopped_at, u64 emulated_ticks);

private:
    struct Stop {
        std::atomic<u32> times;
        std::atomic<u64> emulated_ticks; ///< Until built code went on
    };
    struct Module {
        std::string name;
        u64 base{};
        std::vector<u8> image;
        u64 text_offset{};
        u64 text_size{};
        std::filesystem::path folder;
        std::unique_ptr<Recompiler::Module> source;
        std::vector<std::pair<u32, u32>> places; ///< Where the code is entered or goes on, and in which function
        std::unique_ptr<Recompiler::Image> code;
        /// Functions that look first whether the GPU watches a page. They took the place of `code`'s.
        std::vector<std::unique_ptr<Recompiler::Image>> checked;
        std::vector<std::unique_ptr<Recompiler::FaultRange>> faults;
        std::unordered_map<u32, u32> refused; ///< Accesses to watched pages by function, until it is checked
        std::vector<u32> wanted;              ///< Functions to build with a check
    };

    /// Emulation goes on with zeros where a game reads what it never mapped. So does built code: the
    /// page gets memory of its own until the game maps it.
    bool OpenNothing(u64 address) const;
    bool OnFault(Module& module, const Recompiler::Image& code, u64 address, std::optional<bool> write, u64 pc);
    void WatchFaults(Module& module, const Recompiler::Image& code);
    /// Puts functions with a check in the place of the ones without.
    bool UseChecked(Module& module, std::span<const std::vector<u8>> objects);
    void BuildChecked(std::stop_token stop);

    Kernel::KProcess& process;
    std::vector<Module> modules;
    std::vector<Recompiler::Code> table; ///< By instruction from code_begin. The first says "none"
    std::vector<u32> resumes;            ///< By instruction: where in `resumed` the function is, or 0
    std::vector<Recompiler::Code> resumed;
    u64 code_begin{};
    u64 memory{};
    struct Fault {
        u32 times{};
        u64 ticks{};
        std::set<u64> pages;
    };
    std::mutex faults_mutex;
    std::condition_variable_any faults_wanted;
    std::map<std::pair<const Module*, u32>, Fault> fault_counts; ///< By function, with the stats
    std::unique_ptr<Stop[]> stops; ///< Like `table`. The first is for everything outside the modules
    std::atomic<u64> built_total{};
    std::atomic<u64> emulated_total{};
    std::atomic<u64> next_report{};
    std::jthread checker; ///< Last, so that it ends first
};

} // namespace Core
