// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <memory>

#include "common/common_types.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/sgsr2.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class DescriptorPool;
class Device;
class MemoryAllocator;
class Scheduler;

/// A game's motion for one SGSR2 frame.
struct Sgsr2Motion {
    /// Each pixel's previous position minus its current one, in render pixels: an R16G16_SFLOAT
    /// image at the frame's extent, sampled. Null when the game has no motion for the frame.
    VkImageView view{};
    /// Why the history can't continue, as the game's camera sees it; None to keep it.
    VideoCommon::Sgsr2::ResetReason reset{};
    /// The camera has not moved since the previous frame.
    bool static_camera{};
    /// Horizontal field of view in radians, for SGSR2's depth edge weighting.
    float horizontal_fov{};
};

/// A game's source of SGSR2 motion vectors (vk_oot_sgsr2.h has Ocarina of Time's). SGSR2 runs
/// only in a game that has one; the others get SGSR1 EdgeDir (video_core/sgsr2.h).
class Sgsr2MotionProvider {
public:
    virtual ~Sgsr2MotionProvider() = default;

    /// Records the frame's motion, from its scene depth (sampled at extent) where it needs it.
    /// The commands go to the scheduler ahead of SGSR2's passes, outside a render pass.
    [[nodiscard]] virtual Sgsr2Motion RecordMotion(VkImageView depth, VkExtent2D extent) = 0;
};

/// Snapdragon Game Super Resolution 2's two-pass compute variant (sgsr2_convert.comp and
/// sgsr2_upscale.comp) as temporal anti-aliasing: the frame's color is accumulated against a
/// history reprojected with the provider's motion, at the same resolution. Game independent.
class Sgsr2Pass {
public:
    struct Frame {
        VkImageView color;       ///< Scene color, sampled at extent.
        VkImageView depth;       ///< Scene depth (D32), sampled at depth_extent.
        VkImageView target;      ///< B10G11R11 storage view written at extent.
        VkExtent2D extent;       ///< Render resolution of the color and the target.
        VkExtent2D depth_extent; ///< The depth is copied to extent when this differs.
        u64 frame;               ///< Frame number: a gap drops the history.
        const void* channel;     ///< GPU channel: a change drops the history.
        unsigned scale;          ///< Resolution scaling: a change drops the history.
    };

    Sgsr2Pass(const Device& device, Scheduler& scheduler, DescriptorPool& pool,
              ComputePassDescriptorQueue& queue, MemoryAllocator& allocator);
    ~Sgsr2Pass();

    /// Drops the history before the next frame.
    void Reset(VideoCommon::Sgsr2::ResetReason reason = VideoCommon::Sgsr2::ResetReason::Fallback);
    /// Why the last recorded frame started a new history (None when it continued one).
    [[nodiscard]] VideoCommon::Sgsr2::ResetReason LastResetReason() const;
    /// Why the last Record returned false.
    [[nodiscard]] const char* FailureReason() const;

    /// Records the provider's motion and SGSR2's passes into the frame's target. False when the
    /// frame can't be built: the target is left alone and the history is dropped.
    bool Record(const Frame& frame, Sgsr2MotionProvider& provider);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};

} // namespace Vulkan
