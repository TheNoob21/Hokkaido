// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "video_core/oot_temporal.h"
#include "video_core/renderer_vulkan/vk_ocarina_camera_motion.h"

namespace Vulkan {
class OotSgsr2 {
public:
    OotSgsr2(const Device& device, Scheduler& scheduler, DescriptorPool& pool,
             ComputePassDescriptorQueue& queue, MemoryAllocator& allocator);
    ~OotSgsr2();
    void Reset(VideoCommon::OotTemporal::ResetReason reason =
                   VideoCommon::OotTemporal::ResetReason::Fallback);
    VideoCommon::OotTemporal::ResetReason LastResetReason() const;
    const char* FailureReason() const;
    bool Record(VkImageView color, VkImageView depth, VkImageView target, VkExtent2D extent,
                const std::array<f32, 16>& current, const std::array<f32, 16>& previous,
                const OcarinaActorMesh& mesh, u64 frame, const void* channel, unsigned scale,
                float horizontal_fov);

private:
    struct Impl;
    std::unique_ptr<Impl> impl;
};
} // namespace Vulkan
