// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <atomic>
#include <cstdlib>

namespace VideoCore {

/// What the fence the current thread is about to signal releases, for EDEN_NX2_FENCE_FLUSH_WAIT
/// (FenceManager::SignalFence). Set around the call by the signalling site.
enum class FenceKind : int {
    Other = 0,
    Syncpoint,
    ComputeRelease, ///< KeplerCompute semaphore and QMD completion releases
    ListSync,       ///< DmaPusher's synced command lists (sync_memory_operations)
    Reference,      ///< FenceManager::SignalReference (the puller's RefCnt method)
    ForcedWait,     ///< FenceManager::WaitPendingFences(true): its caller waits for the host GPU
};

inline thread_local FenceKind g_signal_fence_kind = FenceKind::Other;

/// EDEN_NX2_FENCE_FLUSH_WAIT level, 0 when unset (read once).
[[nodiscard]] inline int FenceFlushWaitLevel() {
    static const int level = [] {
        const char* value = std::getenv("EDEN_NX2_FENCE_FLUSH_WAIT");
        if (value == nullptr) {
            return 0;
        }
        // a = 10: only SignalReference fences; b = 11: the other fences but references,
        // syncpoints, compute releases and synced lists.
        if (value[0] == 'a' || value[0] == 'b') {
            return 10 + (value[0] - 'a');
        }
        const bool known = value[0] >= '1' && value[0] <= '9' && value[0] != '7';
        return known ? value[0] - '0' : 0;
    }();
    return level;
}

/// EDEN_NX2_FENCE_FLUSH_WAIT=7 (disabled: it froze FEFW ~45 s in, a wait that never ended; the
/// level is ignored): compute semaphore/QMD releases wait for the host GPU, and the
/// split counts them as fenced writes (as default fences do), so nothing reads their words before
/// they landed. Level 5 delayed them while the split still counted them as landed when the back
/// ran them: FEFW's 3D work then read the old words and drew no lighting at all.
[[nodiscard]] inline bool ComputeReleasesFenced() {
    return FenceFlushWaitLevel() == 7;
}

/// Which caller asked for the forced wait (FenceManager::WaitPendingFences(true)), for the per-site
/// counters and EDEN_NX2_FORCED_WAIT_SKIP. Set around the rasterizer's ReleaseFences call.
enum class ForcedWaitSite : int {
    Unknown = 0,
    ResumeAcquire,   ///< Puller::CanResumeAcquire (delayed fences)
    TriggerAcquire,  ///< Puller::ProcessSemaphoreTriggerMethod, Switch 2 path
    LegacyAcquire,   ///< Puller::ProcessSemaphoreTriggerMethod, older loop
    SemaphoreAcquire, ///< Puller::ProcessSemaphoreAcquire
    ExecuteAcquire,  ///< Puller::ProcessSemaphoreExecute
    SyncpointAcquire, ///< Puller::ProcessFenceActionMethod (Acquire)
    QuerySync,       ///< QueryCacheBase::RequestGuestHostSync
    Count,
};

inline thread_local ForcedWaitSite g_forced_wait_site = ForcedWaitSite::Unknown;
inline std::array<std::atomic<unsigned long long>, static_cast<int>(ForcedWaitSite::Count)>
    g_forced_wait_counts{};

/// EDEN_NX2_FORCED_WAIT_SKIP=<mask> (diagnosis): bit n set = site n's forced wait does not wait
/// for the host GPU (the Immediate behaviour before FENCE_FORCED_WAIT), to find which sites
/// need it.
[[nodiscard]] inline bool ForcedWaitSkipped(ForcedWaitSite site) {
    static const unsigned mask = [] {
        const char* value = std::getenv("EDEN_NX2_FORCED_WAIT_SKIP");
        return value != nullptr ? static_cast<unsigned>(std::strtoul(value, nullptr, 0)) : 0U;
    }();
    return ((mask >> static_cast<int>(site)) & 1U) != 0;
}

/// Sets g_forced_wait_site for one scope.
struct ForcedWaitSiteScope {
    explicit ForcedWaitSiteScope(ForcedWaitSite site) : previous{g_forced_wait_site} {
        g_forced_wait_site = site;
    }
    ~ForcedWaitSiteScope() {
        g_forced_wait_site = previous;
    }
    ForcedWaitSiteScope(const ForcedWaitSiteScope&) = delete;
    ForcedWaitSiteScope& operator=(const ForcedWaitSiteScope&) = delete;

private:
    ForcedWaitSite previous;
};

/// Sets g_signal_fence_kind for one scope.
struct FenceKindScope {
    explicit FenceKindScope(FenceKind kind) : previous{g_signal_fence_kind} {
        g_signal_fence_kind = kind;
    }
    ~FenceKindScope() {
        g_signal_fence_kind = previous;
    }
    FenceKindScope(const FenceKindScope&) = delete;
    FenceKindScope& operator=(const FenceKindScope&) = delete;

private:
    FenceKind previous;
};

} // namespace VideoCore
