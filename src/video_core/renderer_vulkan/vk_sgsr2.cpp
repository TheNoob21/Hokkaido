// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstring>
#include <optional>

#include "common/common_types.h"
#include "video_core/host_shaders/sgsr2_convert_comp_spv.h"
#include "video_core/host_shaders/sgsr2_depth_resample_comp_spv.h"
#include "video_core/host_shaders/sgsr2_upscale_comp_spv.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_sgsr2.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"

namespace Vulkan {
namespace {
using VideoCommon::Sgsr2::ResetReason;

constexpr VkImageSubresourceRange RANGE{VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
constexpr VkImageUsageFlags USAGE =
    VK_IMAGE_USAGE_STORAGE_BIT | VK_IMAGE_USAGE_SAMPLED_BIT | VK_IMAGE_USAGE_TRANSFER_DST_BIT;
/// SGSR2's passes take up to fourteen descriptor entries (two for a depth resample); the rest is
/// room for the provider's motion pass, so that no Acquire in between has to wait for the worker.
constexpr size_t DESCRIPTOR_ENTRIES = 20;

struct alignas(16) Params {
    std::array<u32, 2> render_size;
    std::array<u32, 2> display_size;
    std::array<float, 2> render_rcp;
    std::array<float, 2> display_rcp;
    std::array<float, 2> jitter{};
    std::array<float, 2> padding{};
    std::array<float, 16> clip_to_previous{}; // reserved; motion comes from the provider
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

constexpr std::array DEPTH_BINDINGS{
    VkDescriptorSetLayoutBinding{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1,
                                 VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
    VkDescriptorSetLayoutBinding{1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 1,
                                 VK_SHADER_STAGE_COMPUTE_BIT, nullptr},
};
constexpr std::array DEPTH_TEMPLATES{
    VkDescriptorUpdateTemplateEntry{0, 0, 1, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 0,
                                    sizeof(DescriptorUpdateEntry)},
    VkDescriptorUpdateTemplateEntry{1, 0, 1, VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                                    sizeof(DescriptorUpdateEntry), sizeof(DescriptorUpdateEntry)},
};
constexpr DescriptorBankInfo DEPTH_BANK{.textures = 1, .images = 1, .score = 2};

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
         vk::Span<VkDescriptorSetLayoutBinding> bindings,
         vk::Span<VkDescriptorUpdateTemplateEntry> templates, const DescriptorBankInfo& bank,
         std::span<const u32> code_)
        : ComputePass(device_, scheduler_, pool_, bindings, templates, bank, {}, code_) {}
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
              VkDescriptorSetLayout convert_layout, VkDescriptorSetLayout upscale_layout,
              VkDescriptorSetLayout depth_layout)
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
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 7},
            VkDescriptorPoolSize{VK_DESCRIPTOR_TYPE_STORAGE_IMAGE, 5},
        };
        descriptor_pool = device.GetLogical().CreateDescriptorPool({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
            .maxSets = 3,
            .poolSizeCount = static_cast<u32>(sizes.size()),
            .pPoolSizes = sizes.data(),
        });
        const std::array layouts{convert_layout, upscale_layout, depth_layout};
        sets = descriptor_pool.Allocate({
            .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO,
            .descriptorPool = *descriptor_pool,
            .descriptorSetCount = static_cast<u32>(layouts.size()),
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
    /// The scene depth at extent, made the first time it is not scaled like the color.
    std::optional<Image> depth;
    // Keep old extent generations alive until every scheduler tick using them completes.
    std::shared_ptr<HistoryImages> history;
};
} // namespace

struct Sgsr2Pass::Impl {
    Impl(const Device& device_, Scheduler& scheduler_, DescriptorPool& pool,
         ComputePassDescriptorQueue& queue_, MemoryAllocator& allocator_)
        : device{device_}, scheduler{scheduler_}, queue{queue_}, allocator{allocator_},
          convert{device, scheduler, pool, BINDINGS, TEMPLATES, BANK, SGSR2_CONVERT_COMP_SPV},
          upscale{device, scheduler, pool, BINDINGS, TEMPLATES, BANK, SGSR2_UPSCALE_COMP_SPV},
          depth_resample{device,
                         scheduler,
                         pool,
                         DEPTH_BINDINGS,
                         DEPTH_TEMPLATES,
                         DEPTH_BANK,
                         SGSR2_DEPTH_RESAMPLE_COMP_SPV} {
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
    /// Records SGSR2's two passes from the frame's inputs alone (and SGSR2's own images).
    void Dispatch(FrameSlot& slot, HistoryImages& history, const TemporalUpscaleInputs& in);

    const Device& device;
    Scheduler& scheduler;
    ComputePassDescriptorQueue& queue;
    MemoryAllocator& allocator;
    Pass convert, upscale, depth_resample;
    vk::Sampler point, linear;
    std::array<std::unique_ptr<FrameSlot>, 4> slots;
    std::shared_ptr<HistoryImages> history;
    VideoCommon::Sgsr2::Stamp last;
    unsigned last_scale{};
    std::chrono::steady_clock::time_point last_time{};
    ResetReason invalidated{ResetReason::FirstUse};
    ResetReason last_reset{ResetReason::FirstUse};
    const char* failure{"none"};
};

Sgsr2Pass::Sgsr2Pass(const Device& device, Scheduler& scheduler, DescriptorPool& pool,
                     ComputePassDescriptorQueue& queue, MemoryAllocator& allocator)
    : impl{std::make_unique<Impl>(device, scheduler, pool, queue, allocator)} {}
Sgsr2Pass::~Sgsr2Pass() = default;

void Sgsr2Pass::Reset(ResetReason reason) {
    impl->invalidated = reason;
}

ResetReason Sgsr2Pass::LastResetReason() const {
    return impl->last_reset;
}

const char* Sgsr2Pass::FailureReason() const {
    return impl->failure;
}

bool Sgsr2Pass::Record(const Frame& frame, Sgsr2MotionProvider& provider) {
    auto& s = *impl;
    const VkExtent2D extent = frame.extent;
    const VkExtent2D output = frame.output_extent;
    const auto fail = [&](const char* reason) {
        s.failure = reason;
        Reset();
        return false;
    };
    if (!frame.color || !frame.depth || !frame.target || !extent.width || !extent.height)
        return fail("null SGSR2 input handle or extent");
    if (!VideoCommon::Sgsr2::SupportedOutput({extent.width, extent.height},
                                             {output.width, output.height}))
        return fail("SGSR2 output not 1x to 2x the render resolution");
    if (!s.point || !s.linear || !s.convert.Ready() || !s.upscale.Ready() ||
        !s.depth_resample.Ready())
        return fail("missing SGSR2 sampler or pipeline");
    s.scheduler.GetMasterSemaphore().Refresh();
    const auto it = std::ranges::find_if(
        s.slots, [&](const auto& entry) { return !entry || s.scheduler.IsFree(entry->tick); });
    if (it == s.slots.end())
        return fail("SGSR2 scheduler slots busy");
    if (!*it || (*it)->extent.width != extent.width || (*it)->extent.height != extent.height)
        *it = std::make_unique<FrameSlot>(s.device, s.allocator, extent, s.convert.SetLayout(),
                                          s.upscale.SetLayout(), s.depth_resample.SetLayout());
    // A history of another size (the output turned full size or back, or a new extent) is let go
    // of before the new one is made. Slots whose work is done drop their reference to it now; the
    // others hold it until a later frame finds their work done, as the GPU may still read it.
    if (s.history &&
        (s.history->extent.width != output.width || s.history->extent.height != output.height)) {
        s.history.reset();
    }
    for (auto& entry : s.slots) {
        if (entry && entry->history && entry->history != s.history &&
            s.scheduler.IsFree(entry->tick)) {
            entry->history.reset();
        }
    }
    if (!s.history)
        s.history = std::make_shared<HistoryImages>(s.device, s.allocator, output);
    auto& slot = **it;
    slot.tick = s.scheduler.CurrentTick();
    slot.history = s.history;
    auto& history = *s.history;
    const VideoCommon::Sgsr2::Stamp now{frame.frame,
                                        frame.channel,
                                        {extent.width, extent.height},
                                        true,
                                        {output.width, output.height}};
    const ResetReason stream_reset = VideoCommon::Sgsr2::StreamResetReason(
        s.last, s.last_scale, now, frame.scale, s.invalidated);
    for (const auto* image :
         {&slot.converted, &slot.ycocg, &history.images[0], &history.images[1]}) {
        if (!image->image || !image->view || image->image.IsUnbacked())
            return fail("null or unbacked SGSR2 intermediate/history");
    }
    if (!slot.uniform || slot.uniform.Mapped().size() < sizeof(Params) || !slot.descriptor_pool ||
        !slot.sets[0] || !slot.sets[1] || !slot.sets[2])
        return fail("missing SGSR2 uniform or descriptor set");
    // A depth that is not scaled like the color (only one of them could be rescaled) is copied
    // to the render resolution here; changing the scale of the game's own image instead made the
    // texture cache re-create its views and framebuffers, and below 1x its full-size image, every
    // time the game scaled it back.
    const bool resample =
        frame.depth_extent.width != extent.width || frame.depth_extent.height != extent.height;
    if (resample) {
        if (!slot.depth)
            slot.depth.emplace(s.device, s.allocator, extent, VK_FORMAT_R32_SFLOAT);
        if (!slot.depth->image || !slot.depth->view || slot.depth->image.IsUnbacked())
            return fail("null or unbacked SGSR2 depth copy");
    }
    s.queue.Acquire(s.scheduler, DESCRIPTOR_ENTRIES);
    s.scheduler.RequestOutsideRenderPassOperationContext();
    VkImageView depth = frame.depth;
    if (resample) {
        const VkImage copy = *slot.depth->image;
        s.scheduler.Record([copy](vk::CommandBuffer cmd) {
            const VkMemoryBarrier inputs{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                         .srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT,
                                         .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
            const VkImageMemoryBarrier output = ImageBarrier(
                copy, VK_IMAGE_LAYOUT_UNDEFINED, VK_ACCESS_NONE, VK_ACCESS_SHADER_WRITE_BIT);
            cmd.PipelineBarrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, inputs, {}, output);
        });
        s.queue.Acquire(s.scheduler, 2);
        s.queue.AddSampledImage(frame.depth, *s.point);
        s.queue.AddImage(*slot.depth->view);
        s.depth_resample.Update(slot.sets[2], s.queue.UpdateData());
        s.depth_resample.Record(s.scheduler, slot.sets[2], extent);
        s.scheduler.Record([](vk::CommandBuffer cmd) {
            const VkMemoryBarrier resampled{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                            .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                            .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
            cmd.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT |
                                    VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT,
                                0, resampled);
        });
        depth = *slot.depth->view;
    }
    const Sgsr2Motion motion = provider.RecordMotion(depth, extent);
    if (!motion.view)
        return fail("motion resources or transform unavailable");
    // The history's own reasons come first, then the game's camera.
    const ResetReason reset_reason =
        stream_reset != ResetReason::None ? stream_reset : motion.reset;
    const bool reset = reset_reason != ResetReason::None;
    const auto time = std::chrono::steady_clock::now();
    s.Dispatch(slot, history,
               {
                   .color = frame.color,
                   .depth = depth,
                   .motion = motion.view,
                   .target = frame.target,
                   .render_extent = extent,
                   .output_extent = output,
                   .jitter = frame.jitter,
                   .frame_seconds =
                       reset ? 0.0f : std::chrono::duration<float>(time - s.last_time).count(),
                   .horizontal_fov = motion.horizontal_fov,
                   .reset_history = reset,
                   .static_camera = motion.static_camera,
               });
    slot.tick = s.scheduler.CurrentTick();
    s.failure = "none";
    s.last = now;
    s.last_scale = frame.scale;
    s.last_time = time;
    s.invalidated = ResetReason::None;
    s.last_reset = reset_reason;
    s.scheduler.InvalidateState();
    return true;
}

void Sgsr2Pass::Impl::Dispatch(FrameSlot& slot, HistoryImages& history,
                               const TemporalUpscaleInputs& in) {
    const VkExtent2D extent = in.render_extent;
    const VkExtent2D output = in.output_extent;
    Params params{.render_size = {extent.width, extent.height},
                  .display_size = {output.width, output.height},
                  .render_rcp = {1.0f / extent.width, 1.0f / extent.height},
                  .display_rcp = {1.0f / output.width, 1.0f / output.height},
                  .jitter = in.jitter};
    params.horizontal_fov = in.horizontal_fov;
    params.same_camera = in.static_camera;
    params.reset = in.reset_history;
    std::memcpy(slot.uniform.Mapped().data(), &params, sizeof(params));
    slot.uniform.Flush();

    const bool init = !history.initialized;
    const unsigned next = history.next;
    std::array<VkImage, 4> images{*slot.converted.image, *slot.ycocg.image,
                                  *history.images[0].image, *history.images[1].image};
    scheduler.Record([images, init](vk::CommandBuffer cmd) {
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
    queue.Acquire(scheduler, 6);
    queue.AddBuffer(*slot.uniform, 0, sizeof(Params));
    queue.AddSampledImage(in.color, *point);
    queue.AddSampledImage(in.depth, *point);
    queue.AddSampledImage(in.motion, *point);
    queue.AddImage(*slot.converted.view);
    queue.AddImage(*slot.ycocg.view);
    convert.Update(slot.sets[0], queue.UpdateData());
    convert.Record(scheduler, slot.sets[0], extent);
    scheduler.Record([](vk::CommandBuffer cmd) {
        const VkMemoryBarrier converted{.sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                                        .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                                        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT};
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, converted);
    });
    queue.Acquire(scheduler, 6);
    queue.AddBuffer(*slot.uniform, 0, sizeof(Params));
    queue.AddSampledImage(*history.images[1 - next].view, *linear);
    queue.AddSampledImage(*slot.converted.view, *point);
    queue.AddSampledImage(*slot.ycocg.view, *point);
    queue.AddImage(in.target);
    queue.AddImage(*history.images[next].view);
    upscale.Update(slot.sets[1], queue.UpdateData());
    // The upscale pass runs over the output: each output pixel gathers the render pixels around
    // it and its reprojected history.
    upscale.Record(scheduler, slot.sets[1], output);
    scheduler.Record([](vk::CommandBuffer cmd) {
        const VkMemoryBarrier complete{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .srcAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT};
        cmd.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                            VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, complete);
    });
    history.initialized = true;
    history.next = 1 - next;
}

} // namespace Vulkan
