// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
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

/// One frame's inputs to a temporal upscaler, in one plain struct: the passes that consume them
/// read nothing else, so another upscaler or a frame dump can take the same inputs. The views are
/// in the general layout and valid only for the scheduler tick that records the frame. They are
/// views, not images, so a copy command can't take them: a user that needs the data later samples
/// it in a pass of its own.
///
/// Not carried yet, for a learned upscaler once there is one: a confidence for the motion (there
/// is no source; it could come from where the camera motion had depth or the actor replay drew),
/// a mask of the pixels whose motion is the camera's alone, near and far planes for a linear
/// depth, motion in output pixels (motion times output_extent / render_extent), and the jitter
/// with the opposite sign, for a model that samples at the pixel centre plus the jitter.
struct TemporalUpscaleInputs {
    /// Scene color after the game's tonemap, before its output pass and the HUD: B10G11R11,
    /// display-referred (exposure 1), sampled at render_extent.
    VkImageView color{};
    /// Scene depth at render_extent: [0, 1], not reversed, larger is farther (clip z is
    /// 2 * depth - 1). D32, or an R32F copy where it was resampled to render_extent.
    VkImageView depth{};
    /// R16G16_SFLOAT at render_extent: each pixel's previous position minus its current one, in
    /// render pixels, +x right and +y down, between unjittered positions. Camera and the player
    /// character only; no confidence channel.
    VkImageView motion{};
    /// B10G11R11 storage view written at output_extent.
    VkImageView target{};
    /// Host pixels of color, depth and motion.
    VkExtent2D render_extent{};
    /// Host pixels of target and of the history: 1x to 2x render_extent on each axis.
    VkExtent2D output_extent{};
    /// Render pixels, each in [-0.5, 0.5]: the offset added to the scene draws' viewport (+x
    /// right, +y down). The unjittered point shown at pixel centre c lies at c - jitter. Zero
    /// while the scene is drawn without jitter.
    std::array<float, 2> jitter{};
    /// Host time since the previous frame's inputs, in seconds; 0 when the history restarts.
    float frame_seconds{};
    /// Horizontal field of view in radians.
    float horizontal_fov{};
    /// This frame does not continue the previous one: drop the history.
    bool reset_history{};
    /// The camera has not moved since the previous frame.
    bool static_camera{};
};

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
/// sgsr2_upscale.comp): the frame's color is accumulated against a history reprojected with the
/// provider's motion, and written at the output extent, which is the render resolution or up to
/// twice it. Game independent.
class Sgsr2Pass {
public:
    struct Frame {
        VkImageView color;           ///< Scene color, sampled at extent.
        VkImageView depth;           ///< Scene depth (D32), sampled at depth_extent.
        VkImageView target;          ///< B10G11R11 storage view written at output_extent.
        VkExtent2D extent;           ///< Render resolution of the color.
        VkExtent2D output_extent;    ///< Size of the target and the history: 1x to 2x extent.
        VkExtent2D depth_extent;     ///< The depth is copied to extent when this differs.
        std::array<float, 2> jitter; ///< The scene draws' offset (TemporalUpscaleInputs::jitter).
        u64 frame;                   ///< Frame number: a gap drops the history.
        const void* channel;         ///< GPU channel: a change drops the history.
        unsigned scale;              ///< Resolution scaling: a change drops the history.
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
