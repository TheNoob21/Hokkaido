// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"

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
