// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <functional>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "common/common_types.h"
#include "recompiler/guest_state.h"

namespace Recompiler {

/// Built code in memory, ready to run: the objects Compile makes, joined. They are ELF objects on
/// every system, as nothing but this reads them.
class Image {
public:
    /// `guest_base`: where the guest mapped the module. Empty objects are left out.
    /// `emulated` picks functions that leave at once, so that emulation runs them.
    /// `rest` has the functions these call and don't bring themselves.
    Image(std::span<const std::span<const u8>> objects, u64 guest_base,
          const std::function<bool(u32)>& emulated = {}, const Image* rest = nullptr);
    ~Image();
    Image(const Image&) = delete;
    Image& operator=(const Image&) = delete;

    const std::string& Error() const {
        return error;
    }
    /// The code of the function at an offset of the module, or null.
    Code Find(u32 offset) const;
    /// The offsets of all functions it has.
    std::vector<u32> Functions() const;
    /// Sends every call of a function to another one from now on, while others may run it.
    bool Replace(u32 offset, Code code);
    /// The offset of the function that has a host address in its code.
    std::optional<u32> FunctionAt(u64 host) const;
    std::span<const u8> Memory() const {
        return {memory, text_size};
    }

private:
    u8* memory{};
    size_t text_size{}; ///< Code, and after it the tables it reads
    size_t total_size{};
    std::unordered_map<u32, Code> functions;
    std::vector<std::pair<u64, u32>> places; ///< The functions by host address
    std::string error;
};

} // namespace Recompiler
