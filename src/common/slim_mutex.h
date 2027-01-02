// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#ifdef __APPLE__
#include <atomic>
#include <cstdint>
#elif !defined(_WIN32)
#include <shared_mutex>
#endif

namespace Common {

#ifdef _WIN32

class SlimSharedMutex {
public:
    SlimSharedMutex() = default;
    SlimSharedMutex(const SlimSharedMutex&) = delete;
    SlimSharedMutex& operator=(const SlimSharedMutex&) = delete;

    void lock();
    [[nodiscard]] bool try_lock();
    void unlock();

    void lock_shared();
    [[nodiscard]] bool try_lock_shared();
    void unlock_shared();

private:
    void* state{};
};

#elif defined(__APPLE__)

// libc++ builds std::shared_mutex from a mutex and two condition variables there, and puts a
// contended thread to sleep at once, which takes far longer than the short sections it guards.
class SlimSharedMutex {
public:
    SlimSharedMutex() = default;
    SlimSharedMutex(const SlimSharedMutex&) = delete;
    SlimSharedMutex& operator=(const SlimSharedMutex&) = delete;

    void lock();
    [[nodiscard]] bool try_lock();
    void unlock();

    void lock_shared();
    [[nodiscard]] bool try_lock_shared();
    void unlock_shared();

private:
    std::atomic<std::uint32_t> state{}; ///< The number of readers, or Exclusive
    std::atomic<std::uint32_t> sleepers{};
};

#else

using SlimSharedMutex = std::shared_mutex;

#endif

}
