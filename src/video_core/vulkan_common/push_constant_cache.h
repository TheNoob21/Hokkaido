// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <cstring>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan.h"

namespace Vulkan {

/// The push constant ranges one thread last wrote to one command buffer, to find a push that
/// writes what is already there. A range only stays known while nothing can change it: the
/// cache forgets everything when a command buffer begins (any, on any thread: the caller passes
/// a counter of those), when a pipeline is bound, and when a push uses another command buffer or
/// pipeline layout. A push overlapping a known range in a shared stage replaces it.
class PushConstantCache {
public:
    static constexpr u32 MAX_BYTES = 256;
    static constexpr size_t MAX_RANGES = 8;

    /// True when the push would write the bytes the range already holds; otherwise records the
    /// push and returns false.
    bool Push(u64 begin_count, VkCommandBuffer cmdbuf, VkPipelineLayout layout,
              VkShaderStageFlags stages, u32 offset, u32 size, const void* values) noexcept {
        if (begin_count != known_begin_count || cmdbuf != known_cmdbuf || layout != known_layout) {
            Reset();
            known_begin_count = begin_count;
            known_cmdbuf = cmdbuf;
            known_layout = layout;
        }
        const u32 end = offset + size;
        for (size_t i = 0; i < num_ranges; ++i) {
            const Range& range = ranges[i];
            if (range.stages == stages && range.offset == offset && range.size == size) {
                if (std::memcmp(range.bytes.data(), values, size) == 0) {
                    return true;
                }
                break;
            }
        }
        // Forget every range this push changes, including a same-key range with other bytes.
        size_t kept = 0;
        for (size_t i = 0; i < num_ranges; ++i) {
            const Range& range = ranges[i];
            const bool shares_stages = (range.stages & stages) != 0;
            const bool overlaps = range.offset < end && offset < range.offset + range.size;
            if (shares_stages && overlaps) {
                continue;
            }
            if (kept != i) {
                ranges[kept] = range;
            }
            ++kept;
        }
        num_ranges = kept;
        if (size == 0 || size > MAX_BYTES || num_ranges == MAX_RANGES) {
            return false;
        }
        Range& added = ranges[num_ranges++];
        added.stages = stages;
        added.offset = offset;
        added.size = size;
        std::memcpy(added.bytes.data(), values, size);
        return false;
    }

    /// A pipeline was bound to cmdbuf: its layout may not keep the pushed values.
    void BindPipeline(VkCommandBuffer cmdbuf) noexcept {
        if (cmdbuf == known_cmdbuf) {
            Reset();
        }
    }

    void Reset() noexcept {
        num_ranges = 0;
        known_cmdbuf = VK_NULL_HANDLE;
        known_layout = VK_NULL_HANDLE;
    }

    [[nodiscard]] size_t NumRanges() const noexcept {
        return num_ranges;
    }

private:
    struct Range {
        VkShaderStageFlags stages{};
        u32 offset{};
        u32 size{};
        std::array<u8, MAX_BYTES> bytes{};
    };

    u64 known_begin_count{};
    VkCommandBuffer known_cmdbuf{};
    VkPipelineLayout known_layout{};
    size_t num_ranges{};
    std::array<Range, MAX_RANGES> ranges{};
};

} // namespace Vulkan
