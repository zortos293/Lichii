// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdlib>
#include <mutex>
#include <set>
#include <tuple>

#include "common/common_types.h"
#include "common/logging.h"
#include "common/settings.h"

namespace VideoCommon::WritebackSwitches {

inline constexpr u64 DuskbloodsNetworkTestProgramId = 0x0400D1D02399A000ULL;
inline constexpr u64 KirbyForgottenLandNs2eProgramId = 0x04004D300C5AE001ULL;
inline constexpr u64 FireEmblemFortunesWeaveProgramId = 0x04007EF01F8AE000ULL;

/// Titles whose collector and join write-backs and stale-page uploads are on: they sample
/// GPU-written images the collector would drop, which otherwise show recycled host memory
/// (The Duskbloods' rainbow-noise characters, Kirby's garbled loading text, #2422, Fortune's
/// Weave's striped sky and white bloom after menus, #1951). OpenGL gets no write-backs (its
/// staging maps cannot wait for the GPU); Fortune's Weave is off there entirely, stale-page
/// uploads included.
[[nodiscard]] constexpr bool WritebackDefault(u64 program_id, Settings::RendererBackend backend) {
    return program_id == DuskbloodsNetworkTestProgramId ||
           program_id == KirbyForgottenLandNs2eProgramId ||
           (program_id == FireEmblemFortunesWeaveProgramId &&
            backend == Settings::RendererBackend::Vulkan);
}

/// EDEN_NX2_WRITEBACK=1 turns the write-backs on for any title, =0 off for all; unset: the list
/// above. Fire Emblem: Fortune's Weave's sky/haze (atmosphere tables) turned white, rainbow or
/// black at times, the symptom these write-backs fix.
[[nodiscard]] inline int WritebackOverride() {
    static const int value = [] {
        const char* const env = std::getenv("EDEN_NX2_WRITEBACK");
        if (env == nullptr || env[0] == '\0') {
            return -1;
        }
        return env[0] == '0' ? 0 : (env[0] == '2' ? 2 : 1);
    }();
    return value;
}

/// EDEN_NX2_WRITEBACK=2: the same write-backs, but only for images of at most
/// EDEN_NX2_WRITEBACK_MAX_KIB (default 3072) KiB of guest memory. FEFW's atmosphere tables are
/// small; =1 also wrote back and re-uploaded its large render targets (more stutter and flicker).
[[nodiscard]] inline u64 WritebackMaxBytes() {
    static const u64 value = [] {
        if (WritebackOverride() != 2) {
            return ~u64{0};
        }
        const char* const env = std::getenv("EDEN_NX2_WRITEBACK_MAX_KIB");
        const u64 kib = env != nullptr ? std::strtoull(env, nullptr, 10) : 0;
        return (kib != 0 ? kib : u64{3072}) * 1024;
    }();
    return value;
}

/// Whether an image of `bytes` (guest size) takes part in the write-backs.
[[nodiscard]] inline bool WritebackAllows(u64 bytes) {
    return bytes <= WritebackMaxBytes();
}

/// As WritebackAllows; with EDEN_NX2_WRITEBACK=2 it logs each image shape it decides on once (up
/// to 96), so the images the limit keeps or drops can be checked (FEFW's atmosphere tables).
[[nodiscard]] inline bool WritebackAllowsImage(u64 bytes, u32 format, u32 width, u32 height,
                                               u32 depth, const char* site) {
    const bool allowed = WritebackAllows(bytes);
    if (WritebackOverride() == 2) {
        static std::mutex mutex;
        static std::set<std::tuple<u32, u32, u32, u32, bool>> seen;
        std::scoped_lock lock{mutex};
        if (seen.size() < 96 && seen.emplace(format, width, height, depth, allowed).second) {
            LOG_INFO(HW_GPU, "Write-back limit: {} format {} {}x{}x{} {} KiB at {}",
                     allowed ? "keeps" : "drops", format, width, height, depth, bytes / 1024,
                     site);
        }
    }
    return allowed;
}

[[nodiscard]] inline bool WritebackDefault() {
    const int forced = WritebackOverride();
    return forced >= 0 ? forced != 0
                       : WritebackDefault(Settings::GetCurrentProgramID(),
                                          Settings::values.renderer_backend.GetValue());
}

[[nodiscard]] inline bool AnyWritebackOn() {
    return WritebackDefault();
}

[[nodiscard]] inline bool UploadStale() {
    return WritebackDefault();
}

} // namespace VideoCommon::WritebackSwitches
