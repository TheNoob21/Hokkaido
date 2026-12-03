// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan.h"

namespace Vulkan {

/// Command counts a guest dispatch's barrier compares, from vk::CommandWatch on the thread that
/// records the command buffer.
struct DispatchBarrierCounts {
    u64 render_pass_ends{};
    u64 transfers{};
    u64 transform_feedback_ends{};
};

/// Writes recorded since a barrier last made them visible to compute shaders. Shader writes are
/// not tracked: a dispatch barrier always covers them.
struct DispatchBarrierWrites {
    /// A render pass ended without the scheduler's pass end barrier on all of its attachments.
    bool attachments{};
    bool transfers{};
    bool transform_feedback{};
};

/// One VkMemoryBarrier and its stages.
struct DispatchBarrierMasks {
    VkPipelineStageFlags src_stages{};
    VkPipelineStageFlags dst_stages{};
    VkAccessFlags src_access{};
    VkAccessFlags dst_access{};
};

/// Every earlier write of graphics, compute and transfer work, visible to every read of a dispatch
/// and of later indirect commands.
constexpr DispatchBarrierMasks FULL_DISPATCH_BARRIER{
    .src_stages = VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                  VK_PIPELINE_STAGE_TRANSFER_BIT,
    .dst_stages = VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT | VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
    .src_access = VK_ACCESS_MEMORY_WRITE_BIT,
    .dst_access = VK_ACCESS_MEMORY_READ_BIT,
};

/// The barrier before a guest dispatch that names only the writes still pending. Its stages are
/// the full barrier's, so it orders the same work: everything earlier before the dispatch and
/// every later command's indirect argument stage and the stages after it. Shader writes are
/// always named; transfer, attachment and transform feedback writes only when one is pending
/// (attachment writes are otherwise visible through the scheduler's pass end barrier, the others
/// through an earlier dispatch barrier).
constexpr DispatchBarrierMasks NarrowDispatchBarrier(const DispatchBarrierWrites& pending,
                                                     bool transform_feedback_supported) {
    DispatchBarrierMasks masks{
        .src_stages = FULL_DISPATCH_BARRIER.src_stages,
        .dst_stages = FULL_DISPATCH_BARRIER.dst_stages,
        .src_access = VK_ACCESS_SHADER_WRITE_BIT,
        .dst_access = VK_ACCESS_MEMORY_READ_BIT,
    };
    if (pending.transfers) {
        masks.src_access |= VK_ACCESS_TRANSFER_WRITE_BIT;
    }
    if (pending.attachments) {
        masks.src_access |=
            VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
    }
    if (pending.transform_feedback) {
        if (!transform_feedback_supported) {
            // Not expected without the extension; name every write rather than guess.
            masks.src_access = VK_ACCESS_MEMORY_WRITE_BIT;
        } else {
            masks.src_access |= VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT |
                                VK_ACCESS_TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT;
        }
    }
    return masks;
}

/// Which writes the next guest dispatch's barrier must cover. Lives on the thread that records
/// the command buffer, in recording order.
class DispatchBarrierTracker {
public:
    /// Before the scheduler ends its render pass: true when every earlier pass end is covered,
    /// so the pass end barrier leaves no attachment write pending.
    [[nodiscard]] bool PassEndsCovered(u64 render_pass_ends) const noexcept {
        return render_pass_ends == covered.render_pass_ends;
    }

    /// After a pass end barrier that covers every attachment of the pass, when PassEndsCovered
    /// held before it.
    void CoverPassEnds(u64 render_pass_ends) noexcept {
        covered.render_pass_ends = render_pass_ends;
    }

    [[nodiscard]] DispatchBarrierWrites Pending(const DispatchBarrierCounts& now) const noexcept {
        return {
            .attachments = now.render_pass_ends != covered.render_pass_ends,
            .transfers = now.transfers != covered.transfers,
            .transform_feedback = now.transform_feedback_ends != covered.transform_feedback_ends,
        };
    }

    /// A barrier made every write recorded so far visible to compute shaders.
    void Cover(const DispatchBarrierCounts& now) noexcept {
        covered = now;
    }

private:
    DispatchBarrierCounts covered{};
};

} // namespace Vulkan
