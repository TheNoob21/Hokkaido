// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cstring>
#include "common/logging.h"
#include "video_core/host_shaders/sgsr2_convert_comp_spv.h"
#include "video_core/host_shaders/sgsr2_upscale_comp_spv.h"
#include "video_core/oot_temporal.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/renderer_vulkan/vk_oot_sgsr2.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {
namespace {
constexpr VkImageSubresourceRange RANGE{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
constexpr VkImageUsageFlags USAGE =
    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
struct alignas(16) Params {
    std::array<u32, 2> render_size;
    std::array<u32, 2> display_size;
    std::array<float, 2> render_rcp;
    std::array<float, 2> display_rcp;
    std::array<float, 2> jitter{};
    std::array<float, 2> padding{};
    std::array<float, 16> clip_to_previous{}; // reserved; motion comes from the shared pass
    float exposure{1.0f};
    float horizontal_fov{};
    float near_plane{}; // unused by the vendor two-pass shaders
    float min_lerp{0.3f};
    u32 same_camera{};
    u32 reset{};
};
static_assert(sizeof(Params) == 144);
static_assert(offsetof(Params, exposure) == 112 && offsetof(Params, reset) == 132);

constexpr auto BINDINGS = [] {
    std::array<VkDescriptorSetLayoutBinding, 6> result{};
    for (u32 i = 0; i < result.size(); ++i) {
        result[i] = {i,
                     i == 0  ? VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER
                     : i < 4 ? VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER
                             : VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                     1, VK_SHADER_STAGE_COMPUTE_BIT, nullptr};
    }
    return result;
}();
constexpr auto TEMPLATES = [] {
    std::array<VkDescriptorUpdateTemplateEntry, 6> result{};
    for (u32 i = 0; i < result.size(); ++i)
        result[i] = {i,
                     0,
                     1,
                     BINDINGS[i].descriptorType,
                     i * sizeof(DescriptorUpdateEntry),
                     sizeof(DescriptorUpdateEntry)};
    return result;
}();
constexpr DescriptorBankInfo BANK{.uniform_buffers = 1, .textures = 3, .images = 2, .score = 6};

VkImageMemoryBarrier ImageBarrier(VkImage image, VkImageLayout old_layout, VkAccessFlags src,
                                  VkAccessFlags dst) {
    return {.sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
            .srcAccessMask = src,
            .dstAccessMask = dst,
            .oldLayout = old_layout,
            .newLayout = VK_IMAGE_LAYOUT_GENERAL,
            .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
            .image = image,
            .subresourceRange = RANGE};
}

struct Image {
    Image(const Device& device, MemoryAllocator& allocator, VkExtent2D extent, VkFormat format) {
        image =
            allocator.CreateImage(VkImageCreateInfo{.sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
                                                    .imageType = VK_IMAGE_TYPE_2D,
                                                    .format = format,
                                                    .extent = {extent.width, extent.height, 1},
                                                    .mipLevels = 1,
                                                    .arrayLayers = 1,
                                                    .samples = VK_SAMPLE_COUNT_1_BIT,
                                                    .tiling = VK_IMAGE_TILING_OPTIMAL,
                                                    .usage = USAGE,
                                                    .sharingMode = VK_SHARING_MODE_EXCLUSIVE});
        view = device.GetLogical().CreateImageView(
            VkImageViewCreateInfo{.sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                                  .image = *image,
                                  .viewType = VK_IMAGE_VIEW_TYPE_2D,
                                  .format = format,
                                  .subresourceRange = RANGE});
    }
    vk::Image image;
    vk::ImageView view;
};

class Pass final : public ComputePass {
public:
    Pass(const Device& device_, Scheduler& scheduler_, DescriptorPool& pool_,
         std::span<const u32> code_)
        : ComputePass(device_, scheduler_, pool_, BINDINGS, TEMPLATES, BANK, {}, code_) {}
    bool Ready() const {
        return pipeline && layout && descriptor_template && descriptor_set_layout;
    }
    VkDescriptorSetLayout SetLayout() const {
        return *descriptor_set_layout;
    }
    void Update(VkDescriptorSet set, const void* descriptors) const {
        device.GetLogical().UpdateDescriptorSet(set, *descriptor_template, descriptors);
    }
    void Record(Scheduler& scheduler, VkDescriptorSet set, VkExtent2D extent) {
        scheduler.Record([this, set, extent](vk::CommandBuffer cmd) {
            cmd.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, *pipeline);
            cmd.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, *layout, 0, set, {});
            cmd.Dispatch((extent.width + 7) / 8, (extent.height + 7) / 8, 1);
        });
    }
};

struct HistoryImages {
    HistoryImages(const Device& device, MemoryAllocator& allocator, VkExtent2D size)
        : extent{size}, images{Image{device, allocator, size, VK_FORMAT_R16G16B16A16_SFLOAT},
                               Image{device, allocator, size, VK_FORMAT_R16G16B16A16_SFLOAT}} {}
    VkExtent2D extent;
    std::array<Image, 2> images;
    unsigned next{};
    bool initialized{};
};
struct FrameSlot {
    FrameSlot(const Device& device, MemoryAllocator& allocator, VkExtent2D extent_,
              VkDescriptorSetLayout convert_layout, VkDescriptorSetLayout upscale_layout)
        : extent{extent_}, converted{device, allocator, extent, VK_FORMAT_R16G16B16A16_SFLOAT},
          ycocg{device, allocator, extent, VK_FORMAT_R32_UINT} {
        uniform =
            allocator.CreateBuffer(VkBufferCreateInfo{.sType = VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO,
                                                      .size = sizeof(Params),
                                                      .usage = VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT,
                                                      .sharingMode = VK_SHARING_MODE_EXCLUSIVE},
                                   MemoryUsage::Upload);
        const std::array sizes{
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER, 2},
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 6},
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 4},
        };
        descriptor_pool = device.GetLogical().CreateDescriptorPool({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 2,
            .poolSizeCount = static_cast<u32>(sizes.size()),
            .pPoolSizes = sizes.data(),
        });
        const std::array layouts{convert_layout, upscale_layout};
        sets = descriptor_pool.Allocate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = *descriptor_pool,
            .descriptorSetCount = 2,
            .pSetLayouts = layouts.data(),
        });
        if (sets.IsOutOfPoolMemory())
            throw vk::Exception(VK_ERROR_OUT_OF_POOL_MEMORY);
    }
    VkExtent2D extent;
    u64 tick{};
    Image converted;
    Image ycocg;
    vk::Buffer uniform;
    vk::DescriptorPool descriptor_pool;
    vk::DescriptorSets sets;
    // Keep old extent generations alive until every scheduler tick using them completes.
    std::shared_ptr<HistoryImages> history;
};
} // namespace

struct OotSgsr2::Impl {
    Impl(const Device& device_, Scheduler& scheduler_, DescriptorPool& pool,
         ComputePassDescriptorQueue& queue_, MemoryAllocator& allocator_)
        : device{device_}, scheduler{scheduler_}, queue{queue_}, allocator{allocator_},
          motion{device, scheduler, pool, queue, allocator},
          convert{device, scheduler, pool, SGSR2_CONVERT_COMP_SPV},
          upscale{device, scheduler, pool, SGSR2_UPSCALE_COMP_SPV} {
        VkSamplerCreateInfo info{.sType = VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO,
                                 .magFilter = VK_FILTER_NEAREST,
                                 .minFilter = VK_FILTER_NEAREST,
                                 .mipmapMode = VK_SAMPLER_MIPMAP_MODE_NEAREST,
                                 .addressModeU = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                 .addressModeV = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                 .addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE,
                                 .maxAnisotropy = 1.0f};
        point = device.GetLogical().CreateSampler(info);
        info.magFilter = info.minFilter = VK_FILTER_LINEAR;
        linear = device.GetLogical().CreateSampler(info);
    }
    const Device& device;
    Scheduler& scheduler;
    ComputePassDescriptorQueue& queue;
    MemoryAllocator& allocator;
    OcarinaMotion motion;
    Pass convert, upscale;
    vk::Sampler point, linear;
    std::array<std::unique_ptr<FrameSlot>, 4> slots;
    std::shared_ptr<HistoryImages> history;
    VideoCommon::OotTemporal::History last;
    VideoCommon::OotTemporal::ResetReason invalidated{
        VideoCommon::OotTemporal::ResetReason::FirstUse};
    VideoCommon::OotTemporal::ResetReason last_reset{
        VideoCommon::OotTemporal::ResetReason::FirstUse};
    const char* failure{"none"};
};

OotSgsr2::OotSgsr2(const Device& device, Scheduler& scheduler, DescriptorPool& pool,
                   ComputePassDescriptorQueue& queue, MemoryAllocator& allocator)
    : impl{std::make_unique<Impl>(device, scheduler, pool, queue, allocator)} {}
OotSgsr2::~OotSgsr2() = default;
void OotSgsr2::Reset(VideoCommon::OotTemporal::ResetReason reason) {
    impl->invalidated = reason;
}
VideoCommon::OotTemporal::ResetReason OotSgsr2::LastResetReason() const {
    return impl->last_reset;
}

const char* OotSgsr2::FailureReason() const {
    return impl->failure;
}

bool OotSgsr2::Record(VkImageView color, VkImageView depth, VkImageView target, VkExtent2D extent,
                      const std::array<f32, 16>& current, const std::array<f32, 16>& previous,
                      const OcarinaActorMesh& mesh, u64 frame, const void* channel, unsigned scale,
                      float horizontal_fov) {
    auto& s = *impl;
    const auto fail = [&](const char* reason) {
        s.failure = reason;
        Reset();
        return false;
    };
    if (!color || !depth || !target || !extent.width || !extent.height)
        return fail("null SGSR2 input handle or extent");
    if (!s.point || !s.linear || !s.convert.Ready() || !s.upscale.Ready())
        return fail("missing SGSR2 sampler or pipeline");
    s.scheduler.GetMasterSemaphore().Refresh();
    const auto it = std::ranges::find_if(
        s.slots, [&](const auto& entry) { return !entry || s.scheduler.IsFree(entry->tick); });
    if (it == s.slots.end())
        return fail("SGSR2 scheduler slots busy");
    if (!*it || (*it)->extent.width != extent.width || (*it)->extent.height != extent.height)
        *it = std::make_unique<FrameSlot>(s.device, s.allocator, extent, s.convert.SetLayout(),
                                          s.upscale.SetLayout());
    if (!s.history || s.history->extent.width != extent.width ||
        s.history->extent.height != extent.height) {
        s.history = std::make_shared<HistoryImages>(s.device, s.allocator, extent);
    }
    auto& slot = **it;
    slot.tick = s.scheduler.CurrentTick();
    slot.history = s.history;
    auto& history = *s.history;
    const VideoCommon::OotTemporal::Stamp now{frame, channel, {extent.width, extent.height}, true};
    const auto reset_reason = VideoCommon::OotTemporal::HistoryResetReason(
        s.last, now, scale, current, previous, s.invalidated);
    const bool reset = reset_reason != VideoCommon::OotTemporal::ResetReason::None;
    for (const auto* image :
         {&slot.converted, &slot.ycocg, &history.images[0], &history.images[1]}) {
        if (!image->image || !image->view || image->image.IsUnbacked())
            return fail("null or unbacked SGSR2 intermediate/history");
    }
    if (!slot.uniform || slot.uniform.Mapped().size() < sizeof(Params) || !slot.descriptor_pool ||
        !slot.sets[0] || !slot.sets[1])
        return fail("missing SGSR2 uniform or descriptor set");
    // Reserve all payload storage before motion emits commands; later Acquire cannot drain it.
    s.queue.Acquire(s.scheduler, 14);
    const VkImageView motion = s.motion.Record(depth, extent, current, previous, mesh);
    if (!motion)
        return fail("motion resources or transform unavailable");
    Params params{.render_size = now.extent,
                  .display_size = now.extent,
                  .render_rcp = {1.0f / extent.width, 1.0f / extent.height},
                  .display_rcp = {1.0f / extent.width, 1.0f / extent.height}};
    params.horizontal_fov = horizontal_fov;
    params.same_camera = std::ranges::equal(
        current, previous, [](float a, float b) { return std::abs(a - b) < 1e-5f; });
    params.reset = reset;
    std::memcpy(slot.uniform.Mapped().data(), &params, sizeof(params));
    slot.uniform.Flush();

    const bool init = !history.initialized;
    const unsigned next = history.next;
    std::array<VkImage, 4> images{*slot.converted.image, *slot.ycocg.image,
                                  *history.images[0].image, *history.images[1].image};
    s.scheduler.Record([images, init](vk::CommandBuffer cmd) {
        const VkMemoryBarrier inputs{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                     .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                     .dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                                      VK_ACCESS_SHADER_WRITE_BIT |
                                                      VK_ACCESS_TRANSFER_WRITE_BIT};
        std::array<VkImageMemoryBarrier, 4> barriers;
        const unsigned count = init ? 4u : 2u;
        for (unsigned i = 0; i < count; ++i)
            barriers[i] = ImageBarrier(images[i], VK_IMAGE_LAYOUT_UNDEFINED,
                                       VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
                                       VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT);
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                            0, inputs, {}, vk::Span(barriers.data(), count));
        if (init) {
            for (unsigned i = 2; i < 4; ++i)
                cmd.ClearColorImage(images[i], VK_IMAGE_LAYOUT_GENERAL, VkClearColorValue{}, RANGE);
            const VkMemoryBarrier cleared{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                          .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
                                          .dstAccessMask = VK_ACCESS_SHADER_READ_BIT |
                                                           VK_ACCESS_SHADER_WRITE_BIT};
            cmd.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT,
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, cleared);
        }
    });
    s.queue.Acquire(s.scheduler, 6);
    s.queue.AddBuffer(*slot.uniform, 0, sizeof(Params));
    s.queue.AddSampledImage(color, *s.point);
    s.queue.AddSampledImage(depth, *s.point);
    s.queue.AddSampledImage(motion, *s.point);
    s.queue.AddImage(*slot.converted.view);
    s.queue.AddImage(*slot.ycocg.view);
    s.convert.Update(slot.sets[0], s.queue.UpdateData());
    s.convert.Record(s.scheduler, slot.sets[0], extent);
    s.scheduler.Record([](vk::CommandBuffer cmd) {
        const VkMemoryBarrier converted{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, converted);
    });
    s.queue.Acquire(s.scheduler, 6);
    s.queue.AddBuffer(*slot.uniform, 0, sizeof(Params));
    s.queue.AddSampledImage(*history.images[1 - next].view, *s.linear);
    s.queue.AddSampledImage(*slot.converted.view, *s.point);
    s.queue.AddSampledImage(*slot.ycocg.view, *s.point);
    s.queue.AddImage(target);
    s.queue.AddImage(*history.images[next].view);
    s.upscale.Update(slot.sets[1], s.queue.UpdateData());
    s.upscale.Record(s.scheduler, slot.sets[1], extent);
    s.scheduler.Record([](vk::CommandBuffer cmd) {
        const VkMemoryBarrier complete{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, complete);
    });
    slot.tick = s.scheduler.CurrentTick();
    history.initialized = true;
    history.next = 1 - next;
    s.failure = "none";
    s.last = {now, scale, current};
    s.invalidated = VideoCommon::OotTemporal::ResetReason::None;
    s.last_reset = reset_reason;
    s.scheduler.InvalidateState();
    return true;
}
} // namespace Vulkan
