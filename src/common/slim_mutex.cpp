// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "common/slim_mutex.h"

#ifdef _WIN32

#include <windows.h>

namespace Common {

static_assert(sizeof(SRWLOCK) == sizeof(void*) && alignof(SRWLOCK) == alignof(void*));

namespace {

PSRWLOCK Native(void** state) {
    return reinterpret_cast<PSRWLOCK>(state);
}

}

void SlimSharedMutex::lock() {
    AcquireSRWLockExclusive(Native(&state));
}

bool SlimSharedMutex::try_lock() {
    return TryAcquireSRWLockExclusive(Native(&state)) != 0;
}

void SlimSharedMutex::unlock() {
    ReleaseSRWLockExclusive(Native(&state));
}

void SlimSharedMutex::lock_shared() {
    AcquireSRWLockShared(Native(&state));
}

bool SlimSharedMutex::try_lock_shared() {
    return TryAcquireSRWLockShared(Native(&state)) != 0;
}

void SlimSharedMutex::unlock_shared() {
    ReleaseSRWLockShared(Native(&state));
}

}

#elif defined(__APPLE__)

#include "common/progress_counter.h"

namespace Common {

namespace {

constexpr std::uint32_t Exclusive = ~std::uint32_t{0};
constexpr int SpinCount = 1024;

template <typename TryLock>
void Acquire(std::atomic<std::uint32_t>& state, std::atomic<std::uint32_t>& sleepers,
             TryLock&& try_lock) {
    for (int spin = 0; spin < SpinCount; ++spin) {
        if (try_lock()) {
            return;
        }
        CpuRelax();
    }
    // An unlock changes the state before it reads the sleepers, so it sees this one or this one
    // sees its change.
    sleepers.fetch_add(1);
    for (;;) {
        const std::uint32_t current = state.load();
        if (try_lock()) {
            break;
        }
        if (current != 0) {
            state.wait(current);
        }
    }
    sleepers.fetch_sub(1);
}

}

void SlimSharedMutex::lock() {
    if (!try_lock()) {
        Acquire(state, sleepers, [this] { return try_lock(); });
    }
}

bool SlimSharedMutex::try_lock() {
    std::uint32_t expected = 0;
    return state.load(std::memory_order_relaxed) == 0 &&
           state.compare_exchange_strong(expected, Exclusive);
}

void SlimSharedMutex::unlock() {
    state.store(0);
    if (sleepers.load() != 0) {
        state.notify_all();
    }
}

void SlimSharedMutex::lock_shared() {
    if (!try_lock_shared()) {
        Acquire(state, sleepers, [this] { return try_lock_shared(); });
    }
}

bool SlimSharedMutex::try_lock_shared() {
    std::uint32_t current = state.load(std::memory_order_relaxed);
    while (current != Exclusive) {
        if (state.compare_exchange_weak(current, current + 1)) {
            return true;
        }
    }
    return false;
}

void SlimSharedMutex::unlock_shared() {
    if (state.fetch_sub(1) == 1 && sleepers.load() != 0) {
        state.notify_all();
    }
}

}

#endif
