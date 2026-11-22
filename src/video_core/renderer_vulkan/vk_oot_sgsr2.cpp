// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>
#include <utility>

#include "video_core/oot_temporal.h"
#include "video_core/renderer_vulkan/vk_oot_sgsr2.h"

namespace Vulkan {

OotSgsr2Provider::OotSgsr2Provider(const Device& device, Scheduler& scheduler, DescriptorPool& pool,
                                   ComputePassDescriptorQueue& queue, MemoryAllocator& allocator)
    : motion{device, scheduler, pool, queue, allocator} {}

OotSgsr2Provider::~OotSgsr2Provider() = default;

void OotSgsr2Provider::SetFrame(const std::array<f32, 16>& current,
                                const std::array<f32, 16>& previous, OcarinaActorMesh&& mesh,
                                float horizontal_fov) {
    current_camera = current;
    previous_camera = previous;
    actor = std::move(mesh);
    fov = horizontal_fov;
}

Sgsr2Motion OotSgsr2Provider::RecordMotion(VkImageView depth, VkExtent2D extent) {
    using VideoCommon::Sgsr2::ResetReason;
    const ResetReason reset = last_camera ? VideoCommon::OotTemporal::CameraResetReason(
                                                *last_camera, current_camera, previous_camera)
                                          : ResetReason::FirstUse;
    const VkImageView view = motion.Record(depth, extent, current_camera, previous_camera, actor);
    if (!view)
        return {};
    last_camera = current_camera;
    const bool static_camera = std::ranges::equal(
        current_camera, previous_camera, [](float a, float b) { return std::abs(a - b) < 1e-5f; });
    return {.view = view, .reset = reset, .static_camera = static_camera, .horizontal_fov = fov};
}

} // namespace Vulkan
