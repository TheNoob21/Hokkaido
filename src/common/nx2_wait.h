// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <thread>

#if defined(_MSC_VER) && (defined(_M_X64) || defined(_M_IX86))
#include <intrin.h>
#endif

namespace Common::Nx2Wait {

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

} // namespace Common::Nx2Wait
