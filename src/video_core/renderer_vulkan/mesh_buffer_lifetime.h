// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>

/// Lifetime rules for the staging buffers of emulated mesh draws (RasterizerVulkan::PrepareDraw
/// and StagingBufferPool): a buffer is held while its draw is configured, stamped with the tick
/// that records the draw, and the task buffers share one request.
namespace Vulkan::MeshBufferLifetime {

constexpr bool CanRecycle(bool deferred, bool held, bool tick_free) {
    return !deferred && !held && tick_free;
}

inline bool TouchTick(std::uint64_t& tick, bool deferred, std::uint64_t current) {
    if (deferred || tick >= current)
        return false;
    tick = current;
    return true;
}

inline bool RetickAfterFinish(std::uint64_t& tick, bool deferred, std::uint64_t submitted,
                              std::uint64_t current) {
    if (deferred || tick < submitted)
        return false;
    return TouchTick(tick, false, current);
}

/// Whether an over-cap staging request finishes the GPU. With nothing submitted since the cap's
/// previous finish (`after_last_finish` is the tick that finish left current), a finish frees no
/// pooled buffer: that finish waited for every earlier tick, and every buffer handed out, touched
/// or moved since carries the current tick. It still frees stream buffer regions, so once the
/// pool would pass `ceiling` bytes the request finishes anyway.
constexpr bool CapShouldFinish(std::uint64_t current, std::uint64_t after_last_finish,
                               std::uint64_t pooled, std::uint64_t ceiling) {
    return current != after_last_finish || pooled > ceiling;
}

struct TaskLayout {
    std::uint64_t payload_bytes, offsets_bytes, offsets_start, args_start, total;
};
inline std::optional<TaskLayout> MakeTaskLayout(std::uint32_t groups, std::uint32_t stride,
                                                std::uint64_t alignment, std::uint64_t args_bytes,
                                                std::uint64_t limit) {
    alignment = std::max(alignment, std::uint64_t{256});
    if ((alignment & (alignment - 1)) != 0 || !stride || !args_bytes)
        return std::nullopt;
    const auto maximum = std::numeric_limits<std::uint64_t>::max();
    if (groups && stride > maximum / 4 / groups)
        return std::nullopt;
    const auto payload = std::max(std::uint64_t{groups} * stride * 4, std::uint64_t{16});
    const auto offsets = std::max(std::uint64_t{groups} * 4, std::uint64_t{16});
    const auto align = [alignment](std::uint64_t bytes) -> std::optional<std::uint64_t> {
        if (bytes > maximum - (alignment - 1))
            return std::nullopt;
        return (bytes + alignment - 1) & ~(alignment - 1);
    };
    const auto first = align(payload), second = align(offsets);
    if (!first || !second || *first > maximum - *second || *first + *second > maximum - args_bytes)
        return std::nullopt;
    const auto total = *first + *second + args_bytes;
    if (total > limit)
        return std::nullopt;
    return TaskLayout{payload, offsets, *first, *first + *second, total};
}
} // namespace Vulkan::MeshBufferLifetime
