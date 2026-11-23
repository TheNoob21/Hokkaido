// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <chrono>
#include <thread>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif
#if defined(__linux__)
#include <climits>
#include <linux/futex.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

#include "common/common_types.h"

namespace Common::Nx2Wait {

static_assert(sizeof(std::atomic<u32>) == sizeof(u32) && std::atomic<u32>::is_always_lock_free);

/// One step of a spin-wait. On arm64 `isb`, which waits for the pipeline to drain (about 10 ns
/// on the Snapdragon 8 Elite): `yield` is close to free on current cores, so spins counted in
/// yields ended far sooner than meant (as in SpinRecursiveMutex).
inline void Relax() {
#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
    _mm_pause();
#elif defined(__x86_64__) || defined(__i386__)
    __builtin_ia32_pause();
#elif defined(__aarch64__)
    asm volatile("isb" ::: "memory");
#else
    std::this_thread::yield();
#endif
}

/// Steady clock in nanoseconds. Spinners read it every 64 rounds or so, not every round.
inline u64 NowNs() {
    return static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::steady_clock::now().time_since_epoch())
                                .count());
}

#if defined(__linux__)
inline void Futex(std::atomic<u32>& word, int op, u32 value) {
    (void)syscall(SYS_futex, reinterpret_cast<u32*>(&word), op, value, nullptr, nullptr, 0);
}
#endif

/// Sleeps while `word` holds `seen` (a futex wait at once on Linux and Android, where libc++'s
/// std::atomic wait polls for 4 us, calls sched_yield until 64 us passed and only then sleeps,
/// and starts that again at every wake-up). May return early: callers check their condition
/// again. A waker changes `word` before it calls Wake*.
inline void Sleep(std::atomic<u32>& word, u32 seen) {
#if defined(__linux__)
    Futex(word, FUTEX_WAIT_PRIVATE, seen);
#else
    word.wait(seen, std::memory_order_seq_cst);
#endif
}

inline void WakeOne(std::atomic<u32>& word) {
#if defined(__linux__)
    Futex(word, FUTEX_WAKE_PRIVATE, 1);
#else
    word.notify_one();
#endif
}

inline void WakeAll(std::atomic<u32>& word) {
#if defined(__linux__)
    Futex(word, FUTEX_WAKE_PRIVATE, INT_MAX);
#else
    word.notify_all();
#endif
}

} // namespace Common::Nx2Wait
