// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <array>
#include <optional>

#include "common/common_types.h"
#include "video_core/renderer_vulkan/vk_ocarina_camera_motion.h"
#include "video_core/renderer_vulkan/vk_sgsr2.h"

namespace Vulkan {

/// Ocarina of Time's SGSR2 motion: the camera reprojected from the scene depth, with Link's
/// skinned pose drawn over his own pixels (vk_ocarina_camera_motion.h). The rasterizer captures the
/// camera and the poses while the game draws and hands them over with SetFrame before each
/// Sgsr2Pass::Record.
class OotSgsr2Provider final : public Sgsr2MotionProvider {
public:
    OotSgsr2Provider(const Device& device, Scheduler& scheduler, DescriptorPool& pool,
                     ComputePassDescriptorQueue& queue, MemoryAllocator& allocator);
    ~OotSgsr2Provider() override;

    /// The camera's view projection for this frame and the previous one, Link's two poses (an
    /// empty mesh when they were not captured) and the horizontal field of view.
    void SetFrame(const std::array<f32, 16>& current, const std::array<f32, 16>& previous,
                  OcarinaActorMesh&& mesh, float horizontal_fov);

    Sgsr2Motion RecordMotion(VkImageView depth, VkExtent2D extent) override;

private:
    OcarinaMotion motion;
    std::array<f32, 16> current_camera{};
    std::array<f32, 16> previous_camera{};
    OcarinaActorMesh actor{};
    float fov{};
    /// The current camera of the last frame whose motion was recorded.
    std::optional<std::array<f32, 16>> last_camera;
};

} // namespace Vulkan
