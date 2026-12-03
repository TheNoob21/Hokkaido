// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <algorithm>
#include <vector>
#include <string_view>
#include <string>
#include <map>
#include <mutex>
#include <thread>

#include <fmt/ranges.h>
#include <utility>

#include <fmt/format.h>

#include "video_core/renderer_vulkan/vk_query_cache.h"

#include "common/logging.h"
#include "common/settings.h"
#include "common/dkb_cpu_trace.h"
#include "common/thread.h"
#include "video_core/gpu_logging/gpu_logging.h"
#include "video_core/nx2_profile.h"
#include "video_core/renderer_vulkan/upload_batch.h"
#include "video_core/renderer_vulkan/vk_command_pool.h"
#include "video_core/renderer_vulkan/vk_graphics_pipeline.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_state_tracker.h"
#include "video_core/renderer_vulkan/vk_texture_cache.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

namespace {
std::atomic<u64> g_profile_submits{};
std::atomic<u64> g_profile_renderpasses{};
std::atomic<u64> g_profile_finishes{};
std::atomic<u64> g_profile_skipped_flushes{};
std::atomic<u64> g_profile_finish_ns{};
std::atomic<u64> g_profile_window_start{};
std::mutex g_profile_end_mutex;
std::map<std::string, u64> g_profile_ends;
/// Finishes by caller: count and nanoseconds waited.
std::map<std::string, std::pair<u64, u64>> g_profile_finish_sites;
/// Starvation-aware submission (Scheduler::NoteWork): work recorded since the last submission
/// that is this old, or this many draws, clears and dispatches long, is submitted at once when the
/// host GPU has finished everything submitted.
constexpr std::chrono::microseconds StarveFlushAge{200};
constexpr u32 StarveFlushCommands = 32;

std::string ProfileSite(const char* file, u32 line) {
    std::string_view name{file};
    if (const auto slash = name.find_last_of("/\\"); slash != std::string_view::npos) {
        name.remove_prefix(slash + 1);
    }
    return fmt::format("{}:{}", name, line);
}

void CountRenderPassEnd(const char* file, u32 line) {
    if (!VideoCommon::Nx2Profile::Enabled()) {
        return;
    }
    std::scoped_lock lock{g_profile_end_mutex};
    ++g_profile_ends[ProfileSite(file, line)];
}

void ReportSubmitCounts() {
    const u64 now = VideoCommon::Nx2Profile::Now();
    u64 start = g_profile_window_start.load(std::memory_order_relaxed);
    if (start == 0) {
        g_profile_window_start.compare_exchange_strong(start, now);
        return;
    }
    if (now - start < 10'000'000'000ULL ||
        !g_profile_window_start.compare_exchange_strong(start, now)) {
        return;
    }
    const double seconds = static_cast<double>(now - start) / 1e9;
    LOG_INFO(Render_Vulkan,
             "Scheduler per second: {:.0f} submits, {:.0f} empty flushes skipped, {:.0f} render "
             "passes, {:.0f} finishes waiting {:.1f} ms",
             static_cast<double>(g_profile_submits.exchange(0)) / seconds,
             static_cast<double>(g_profile_skipped_flushes.exchange(0)) / seconds,
             static_cast<double>(g_profile_renderpasses.exchange(0)) / seconds,
             static_cast<double>(g_profile_finishes.exchange(0)) / seconds,
             static_cast<double>(g_profile_finish_ns.exchange(0)) / 1e6 / seconds);
    std::vector<std::pair<u64, std::string>> ends;
    {
        std::scoped_lock lock{g_profile_end_mutex};
        for (const auto& [site, count] : g_profile_ends) {
            ends.emplace_back(count, site);
        }
        g_profile_ends.clear();
    }
    std::sort(ends.rbegin(), ends.rend());
    for (size_t i = 0; i < ends.size() && i < 16; ++i) {
        LOG_INFO(Render_Vulkan, "Render pass ends {:.0f}/s at {}",
                 static_cast<double>(ends[i].first) / seconds, ends[i].second);
    }
    std::vector<std::pair<std::pair<u64, u64>, std::string>> finishes;
    {
        std::scoped_lock lock{g_profile_end_mutex};
        for (const auto& [site, totals] : g_profile_finish_sites) {
            finishes.emplace_back(std::make_pair(totals.second, totals.first), site);
        }
        g_profile_finish_sites.clear();
    }
    std::sort(finishes.rbegin(), finishes.rend());
    for (size_t i = 0; i < finishes.size() && i < 8; ++i) {
        LOG_INFO(Render_Vulkan, "Finishes {:.0f}/s waiting {:.1f} ms/s at {}",
                 static_cast<double>(finishes[i].first.second) / seconds,
                 static_cast<double>(finishes[i].first.first) / 1e6 / seconds,
                 finishes[i].second);
    }
}
}

void Scheduler::CommandChunk::ExecuteAll(vk::CommandBuffer cmdbuf,
                                         vk::CommandBuffer upload_cmdbuf) {
    auto command = first;
    while (command != nullptr) {
        auto next = command->GetNext();
        command->Execute(cmdbuf, upload_cmdbuf);
        command->~Command();
        command = next;
    }
    submit = false;
    command_offset = 0;
    first = nullptr;
    last = nullptr;
}

Scheduler::Scheduler(const Device& device_, StateTracker& state_tracker_)
    : device{device_}, state_tracker{state_tracker_},
      master_semaphore{std::make_unique<MasterSemaphore>(device)},
      command_pool{std::make_unique<CommandPool>(*master_semaphore, device)},
      upload_batch{std::make_unique<UploadBatch>()} {
    if (MasterSemaphore::HangWatchEnabled()) {
        master_semaphore->on_stall = [this](u64 tick, u64 gpu_tick, u64 next_tick, u64 waited_s) {
            ReportStall(tick, gpu_tick, next_tick, waited_s);
        };
        hang_watchdog = std::jthread([this](std::stop_token token) { HangWatchdog(token); });
    }

    if (Common::DkbFrameTrace::Enabled()) {
        const auto physical = device.GetPhysical();
        trace_timestamp_bits =
            physical.GetQueueFamilyProperties()[device.GetGraphicsFamily()].timestampValidBits;
        trace_timestamp_period = physical.GetProperties().limits.timestampPeriod;
        if (trace_timestamp_bits != 0 && trace_timestamp_bits <= 64 && trace_timestamp_period > 0) {
            try {
                trace_query_pool = device.GetLogical().CreateQueryPool({
                    .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                    .queryType = VK_QUERY_TYPE_TIMESTAMP,
                    .queryCount = TraceMaxSubmissions * 2,
                    .pipelineStatistics = 0,
                });
                trace_submissions.resize(TraceMaxSubmissions);
                trace_work_pool = device.GetLogical().CreateQueryPool({
                    .sType = VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                    .queryType = VK_QUERY_TYPE_TIMESTAMP,
                    .queryCount = TraceMaxWork * 2,
                    .pipelineStatistics = 0,
                });
                trace_work_items.resize(TraceMaxWork);
            } catch (const vk::Exception& error) {
                LOG_WARNING(Render_Vulkan, "DKB gpu_timestamp unavailable: {}", error.what());
            }
        } else {
            LOG_INFO(Render_Vulkan, "DKB gpu_timestamp unsupported: valid_bits={} period_ns={}",
                     trace_timestamp_bits, trace_timestamp_period);
        }
    }

    if (FeedTraceEnabled()) {
        feed_trace = std::make_unique<FeedTrace>();
        feed_trace->last_report = std::chrono::steady_clock::now();
    }
    if (feed_trace || narrow_dispatch_barrier_switch.Requested() ||
        skip_push_constants_switch.Requested()) {
        vk::CommandWatch::Activate(feed_trace != nullptr);
        vk::CommandWatch::SetSkipPushConstants(skip_push_constants_switch.On());
    }

    AcquireNewChunk();
    AllocateWorkerCommandBuffer();
    worker_thread = std::jthread([this](std::stop_token token) { WorkerThread(token); });
}

Scheduler::~Scheduler() {
    if (trace_query_pool) {
        WaitWorker();
        worker_thread.request_stop();
        worker_thread.join();
        if (trace_gpu_tick != 0) {
            master_semaphore->Wait(trace_gpu_tick);
        }
    }
}

u64 Scheduler::Flush(VkSemaphore signal_semaphore, VkSemaphore wait_semaphore,
                     std::source_location location) {
    if (state.renderpass) {
        CountRenderPassEnd(location.file_name(), location.line());
    }
    if (VideoCommon::GpuSplit::check_owner) [[unlikely]] {
        VideoCommon::GpuSplit::CheckOwner("Scheduler::Flush");
    }
    // When flushing, we only send data to the worker thread; no waiting is necessary.
    const u64 signal_value = SubmitExecution(signal_semaphore, wait_semaphore);
    AllocateNewContext();
    submitted_serial = record_serial;
    last_flush = std::chrono::steady_clock::now();
    flush_pending = false;
    return signal_value;
}

void Scheduler::CountSkippedFlush() {
    if (VideoCommon::Nx2Profile::Enabled()) {
        g_profile_skipped_flushes.fetch_add(1, std::memory_order_relaxed);
    }
}

bool Scheduler::DeferFlush() {
    // Fences come one per compute release: ~11,500 a second in Hyrule Warriors: Age of
    // Imprisonment fights, each a queue submission (~22,000 a second with the others), which
    // kept the Vulkan worker busy submitting. Batched within 500 us: ~10-15% more fps there.
    // Command list copies after dispatches were ~9,000 more a second, of which the front waited
    // for about 5%.
    static const s64 interval_us = [] {
        const char* value = std::getenv("EDEN_NX2_FENCE_FLUSH_US");
        if (value != nullptr) {
            return static_cast<s64>(std::atoll(value));
        }
        return s64{500};
    }();
    if (interval_us <= 0 || !VideoCommon::GpuSplit::OnBackThread() ||
        std::chrono::steady_clock::now() - last_flush >= std::chrono::microseconds{interval_us}) {
        return false;
    }
    flush_pending = true;
    return true;
}

void Scheduler::FlushDeferred() {
    if (flush_pending) {
        Flush();
    }
}

bool Scheduler::HostGpuIdle() {
    const u64 last_submitted = master_semaphore->CurrentTick() - 1;
    if (master_semaphore->IsFree(last_submitted)) {
        return true;
    }
    master_semaphore->Refresh();
    return master_semaphore->IsFree(last_submitted);
}

void Scheduler::NoteWork() {
    if (work_since_flush++ == 0) {
        first_work = std::chrono::steady_clock::now();
        return;
    }
    // Every fourth: a clock read per draw is cheap, a GPU tick read (an ioctl) is not.
    if ((work_since_flush & 3) != 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    const bool enough =
        work_since_flush >= StarveFlushCommands || now - first_work >= StarveFlushAge;
    // At most one GPU tick read per window while the GPU stays busy.
    if (!enough || now - last_starve_check < StarveFlushAge) {
        return;
    }
    last_starve_check = now;
    if (!HostGpuIdle()) {
        return;
    }
    Flush();
    // The draw, clear or dispatch being prepared is recorded after this submission.
    work_since_flush = 1;
    first_work = now;
}

void Scheduler::OnBackIdle() {
    if (flush_pending) {
        FlushDeferred();
        return;
    }
    // Nothing more comes until the front sends it: a few draws, or the age threshold, are
    // enough here. At most one GPU tick read and submission per window: the back idles often
    // when the front publishes small batches, and a submit per idle would bring back the submit
    // storm DeferFlush batches away.
    if (work_since_flush == 0) {
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if ((work_since_flush < 4 && now - first_work < StarveFlushAge) ||
        now - last_starve_check < StarveFlushAge) {
        return;
    }
    last_starve_check = now;
    if (!HostGpuIdle()) {
        return;
    }
    Flush();
}

void Scheduler::OnFrontListWait(u64 tick) {
    if (!IsSubmitted(tick)) {
        // Copies are submitted right after their writer: only reached if that changes. Without
        // it the waiting channel would wait for the next submission.
        Flush();
        return;
    }
    if (work_since_flush != 0) {
        Flush();
    }
}

bool Scheduler::WaitSubmitted(u64 tick) {
    if (IsSubmitted(tick)) {
        return true;
    }
    auto& split = VideoCommon::GpuSplit::Get();
    split.RequestIdleHook();
    // No time limit: the back can spend seconds on one entry (a large shader's translation),
    // and a fence reported as submitted before it is would release its downloads too early.
    const auto start = std::chrono::steady_clock::now();
    auto next_log = start + std::chrono::seconds{2};
    for (u32 spins = 0; !IsSubmitted(tick); ++spins) {
        if (!split.BackRunning()) {
            return IsSubmitted(tick);
        }
        if (const auto now = std::chrono::steady_clock::now(); now >= next_log) {
            next_log = now + std::chrono::seconds{2};
            LOG_WARNING(Render_Vulkan, "Waited {} s for the GPU thread to submit tick {}",
                        std::chrono::duration_cast<std::chrono::seconds>(now - start).count(),
                        tick);
            split.RequestIdleHook();
        }
        if (spins < 64) {
            std::this_thread::yield();
        } else {
            std::this_thread::sleep_for(std::chrono::microseconds{50});
        }
    }
    return true;
}

void Scheduler::Finish(VkSemaphore signal_semaphore, VkSemaphore wait_semaphore,
                       std::source_location location) {
    if (state.renderpass) {
        CountRenderPassEnd(location.file_name(), location.line());
    }
    if (VideoCommon::GpuSplit::check_owner) [[unlikely]] {
        VideoCommon::GpuSplit::CheckOwner("Scheduler::Finish");
    }
    // When finishing, we need to wait for the submission to have executed on the device.
    const u64 presubmit_tick = CurrentTick();
    const bool profile = VideoCommon::Nx2Profile::Enabled();
    const u64 start = profile ? VideoCommon::Nx2Profile::Now() : 0;
    SubmitExecution(signal_semaphore, wait_semaphore);
    Wait(presubmit_tick);
    AllocateNewContext();
    submitted_serial = record_serial;
    last_flush = std::chrono::steady_clock::now();
    flush_pending = false;
    if (profile) {
        const u64 waited = VideoCommon::Nx2Profile::Now() - start;
        g_profile_finishes.fetch_add(1, std::memory_order_relaxed);
        g_profile_finish_ns.fetch_add(waited, std::memory_order_relaxed);
        std::scoped_lock lock{g_profile_end_mutex};
        auto& site = g_profile_finish_sites[ProfileSite(location.file_name(), location.line())];
        ++site.first;
        site.second += waited;
    }
}

void Scheduler::WaitWorker() {
    DispatchWork();

    // Ensure the queue is drained.
    {
        std::unique_lock ql{queue_mutex};
        event_cv.wait(ql, [this] { return work_queue.empty(); });
    }

    // Now wait for execution to finish.
    std::scoped_lock el{execution_mutex};
}

void Scheduler::MarkFrameEnd(u64 frame) {
    if (Common::DkbFrameTrace::Enabled()) {
        Record([this, frame](vk::CommandBuffer) { trace_frame_end = frame; });
    }
}

void Scheduler::DispatchWork() {
    if (VideoCommon::GpuSplit::check_owner) [[unlikely]] {
        VideoCommon::GpuSplit::CheckOwner("Scheduler::DispatchWork");
    }
    if (uploads_pending) {
        // The worker must receive everything recorded so far.
        FlushUploads();
    }
    if (chunk && !chunk->Empty()) {
        // Waking the worker is a system call (~2% of the GPU thread at one dispatch per 8
        // draws): skip it while the worker is still busy, it pops the queue before waiting.
        bool wake;
        {
            std::scoped_lock ql{queue_mutex};
            work_queue.push(std::move(chunk));
            wake = worker_waiting;
        }
        if (wake) {
            event_cv.notify_all();
        }
        AcquireNewChunk();
    }
}

void Scheduler::RecordUpload(VkBuffer src, VkBuffer dst, std::span<const VkBufferCopy> copies) {
    if (VideoCommon::GpuSplit::check_owner) {
        VideoCommon::GpuSplit::CheckOwner("Scheduler::RecordUpload");
    }
    // Check each region so even a single upload larger than the capacity stays bounded, and
    // overlapping regions within that upload cannot enter the same batch.
    for (const VkBufferCopy& copy : copies) {
        const std::span<const VkBufferCopy> region{&copy, 1};
        if (uploads_pending && !upload_batch->CanAdd(src, dst, region)) {
            FlushUploads();
        }
        upload_batch->Add(src, dst, region);
        uploads_pending = true;
    }
}

void Scheduler::FlushUploads() {
    // Copy the vectors so the recording thread retains their capacity while the worker uses them.
    auto command = [copies = upload_batch->copies, groups = upload_batch->groups](
                       vk::CommandBuffer cmdbuf) { UploadBatch::Record(cmdbuf, copies, groups); };
    upload_batch->copies.clear();
    upload_batch->groups.clear();
    uploads_pending = false;
    Record(std::move(command));
}

void Scheduler::BeginRenderPassImpl(const Framebuffer* framebuffer, VkRenderPass renderpass,
                                    const VkClearValue* clear_values, u32 clear_value_count) {
    if (VideoCommon::Nx2Profile::Enabled()) {
        g_profile_renderpasses.fetch_add(1, std::memory_order_relaxed);
    }
    const VkFramebuffer framebuffer_handle = framebuffer->Handle();
    const VkExtent2D render_area = framebuffer->RenderArea();
    ++render_pass_serial;
    state.renderpass = renderpass;
    state.framebuffer = framebuffer_handle;
    state.render_area = render_area;

    if (GPU::Logging::IsActive() && Settings::values.gpu_log_vulkan_calls.GetValue()) {
        const std::string render_pass_info =
            fmt::format("renderArea={}x{}, numImages={}", render_area.width, render_area.height,
                        framebuffer->NumImages());
        GPU::Logging::GPULogger::GetInstance().LogRenderPassBegin(render_pass_info);
    }

    std::array<VkClearValue, 9> values{};
    for (u32 i = 0; i < clear_value_count && i < values.size(); ++i) {
        values[i] = clear_values[i];
    }
    const bool after_compute = std::exchange(compute_writes_pending, false);
    render_pass_has_resolve = framebuffer->HasResolveAttachments();
    Record([this, renderpass, framebuffer_handle, render_area, values, clear_value_count,
            after_compute](vk::CommandBuffer cmdbuf) {
        if (feed_trace) {
            ++feed_trace->scheduler_passes;
        }
        const VkRenderPassBeginInfo renderpass_bi{
            .sType = VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,
            .pNext = nullptr,
            .renderPass = renderpass,
            .framebuffer = framebuffer_handle,
            .renderArea =
                {
                    .offset = {.x = 0, .y = 0},
                    .extent = render_area,
                },
            .clearValueCount = clear_value_count,
            .pClearValues = clear_value_count != 0 ? values.data() : nullptr,
        };
        if (after_compute) {
            // Draws read compute output as indirect arguments, vertices and resources; nothing
            // else orders those reads after the dispatch.
            static constexpr VkMemoryBarrier COMPUTE_TO_GRAPHICS{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_ALL_GRAPHICS_BIT, 0, COMPUTE_TO_GRAPHICS);
        }
        cmdbuf.BeginRenderPass(renderpass_bi, VK_SUBPASS_CONTENTS_INLINE);
    });
    num_renderpass_images = framebuffer->NumImages();
    renderpass_images = framebuffer->Images();
    renderpass_image_ranges = framebuffer->ImageRanges();
    framebuffer->MarkResolveShadowsUpToDate();
}

void Scheduler::RealizeDeferredClear() {
    if (deferred_clear.framebuffer == nullptr) {
        return;
    }
    const DeferredClear dc = deferred_clear;
    deferred_clear = {};

    std::array<VkClearValue, 9> clear_values{};
    u32 count = 0;
    const RenderPassKey& base = dc.framebuffer->RenderPassKeyBase();
    for (u32 slot = 0; slot < 8; ++slot) {
        if (base.color_formats[slot] == VideoCore::Surface::PixelFormat::Invalid) {
            continue;
        }
        clear_values[count++] = dc.color_values[slot];
    }
    if (base.depth_format != VideoCore::Surface::PixelFormat::Invalid) {
        clear_values[count++] = dc.depth_stencil_value;
    }
    const u32 color_discard_mask =
        dc.framebuffer->DiscardsMsaaColor() ? dc.color_clear_mask : 0u;
    const bool depth_stencil_discard =
        dc.depth_stencil && dc.framebuffer->DiscardsMsaaDepthStencil();
    const VkRenderPass renderpass = dc.framebuffer->RenderPassVariant(
        dc.color_clear_mask, dc.depth_stencil, color_discard_mask, depth_stencil_discard);
    EndRenderPass();
    BeginRenderPassImpl(dc.framebuffer, renderpass, clear_values.data(), count);
}

bool Scheduler::DeferColorClear(const Framebuffer* framebuffer, u32 rt_slot,
                                const VkClearValue& value) {
    if (IsRenderPassActive()) {
        return false;
    }
    if (deferred_clear.framebuffer != nullptr && deferred_clear.framebuffer != framebuffer) {
        RealizeDeferredClear();
        EndRenderPass();
    }
    deferred_clear.framebuffer = framebuffer;
    deferred_clear.color_clear_mask |= 1u << rt_slot;
    deferred_clear.color_values[rt_slot] = value;
    return true;
}

bool Scheduler::DeferDepthStencilClear(const Framebuffer* framebuffer, const VkClearValue& value) {
    if (IsRenderPassActive()) {
        return false;
    }
    if (deferred_clear.framebuffer != nullptr && deferred_clear.framebuffer != framebuffer) {
        RealizeDeferredClear();
        EndRenderPass();
    }
    deferred_clear.framebuffer = framebuffer;
    deferred_clear.depth_stencil = true;
    deferred_clear.depth_stencil_value = value;
    return true;
}

void Scheduler::FlushDeferredClear() {
    if (deferred_clear.framebuffer == nullptr) {
        return;
    }
    RealizeDeferredClear();
    EndRenderPass();
}

void Scheduler::RequestRenderpass(const Framebuffer* framebuffer, std::source_location location) {
    if (deferred_clear.framebuffer == framebuffer) {
        RealizeDeferredClear();
        return;
    }
    const VkRenderPass renderpass = framebuffer->RenderPass();
    const VkFramebuffer framebuffer_handle = framebuffer->Handle();
    const VkExtent2D render_area = framebuffer->RenderArea();
    // A draw continues the active pass whenever the same framebuffer and area are bound. The
    // render-pass *variant* (a deferred clear's loadOp=CLEAR form) is only meaningful at begin -
    // loadOps are applied once, and the base/variant passes are render-pass-compatible (only
    // loadOp/storeOp differ). Comparing the exact handle here made every draw after a deferred
    // clear restart the pass and re-LOAD what was just CLEARed (~118 MB of attachment traffic per
    // world-target turn). The framebuffer handle already fixes the attachment structure and key,
    // so it is the correct identity to compare.
    if (state.renderpass && framebuffer_handle == state.framebuffer &&
        render_area.width == state.render_area.width &&
        render_area.height == state.render_area.height) {
        return;
    }
    if (state.renderpass) {
        CountRenderPassEnd(location.file_name(), location.line());
    }
    // Ends any active pass and realizes a deferred clear
    EndRenderPass();
    BeginRenderPassImpl(framebuffer, renderpass, nullptr, 0);
}

void Scheduler::RequestOutsideRenderPassOperationContext(std::source_location location) {
    if (state.renderpass) {
        CountRenderPassEnd(location.file_name(), location.line());
    }
    EndRenderPass();
}

bool Scheduler::UpdateGraphicsPipeline(GraphicsPipeline* pipeline) {
    if (state.graphics_pipeline == pipeline) {
        if (pipeline && pipeline->UsesExtendedDynamicState() &&
            state.needs_state_enable_refresh) {
            state_tracker.InvalidateStateEnableFlag();
            state.needs_state_enable_refresh = false;
        }
        return false;
    }

    state.graphics_pipeline = pipeline;

    if (!pipeline) {
        return true;
    }

    if (!pipeline->UsesExtendedDynamicState()) {
        state.needs_state_enable_refresh = true;
    } else if (state.needs_state_enable_refresh) {
        state_tracker.InvalidateStateEnableFlag();
        state.needs_state_enable_refresh = false;
    }

    return true;
}

bool Scheduler::UpdateRescaling(bool is_rescaling, bool mesh_layout) {
    if (state.rescaling_defined && is_rescaling == state.is_rescaling &&
        mesh_layout == state.mesh_layout) {
        return false;
    }
    state.rescaling_defined = true;
    state.is_rescaling = is_rescaling;
    state.mesh_layout = mesh_layout;
    return true;
}

bool Scheduler::UpdateDescriptorBufferChunk(u32 descriptor_chunk) {
    if (state.descriptor_buffer_bound && descriptor_chunk == state.descriptor_buffer_chunk) {
        return false;
    }
    state.descriptor_buffer_bound = true;
    state.descriptor_buffer_chunk = descriptor_chunk;
    return true;
}

void Scheduler::TraceDrawBinds(const DrawBinds& draw) {
    LastDrawBinds& last{last_draw_binds};
    const auto same_bytes = [](const std::vector<std::byte>& previous,
                               std::span<const std::byte> bytes) {
        return previous.size() == bytes.size() &&
               (bytes.empty() || std::memcmp(previous.data(), bytes.data(), bytes.size()) == 0);
    };
    DrawTraceFlag flags{DrawTraceFlag::Draw};
    ++bind_stats.draws;
    if (draw.bind_pipeline) {
        flags |= DrawTraceFlag::PipelineBound;
        ++bind_stats.pipeline_binds;
        if (last.valid && last.shader_hashes == draw.shader_hashes) {
            flags |= DrawTraceFlag::SameShaders;
            ++bind_stats.pipeline_same_shaders;
        }
        if (last.valid && last.pipeline == draw.pipeline) {
            ++bind_stats.pipeline_rebinds;
        }
    }
    const bool same_descriptors{last.valid && same_bytes(last.descriptors, draw.descriptors)};
    if (!same_descriptors) {
        flags |= DrawTraceFlag::DescriptorsChanged;
    }
    switch (draw.descriptor_bind) {
    case DescriptorBind::None:
        break;
    case DescriptorBind::Push:
        ++bind_stats.push_descriptors;
        break;
    case DescriptorBind::BufferOffset:
        ++bind_stats.buffer_offsets;
        break;
    case DescriptorBind::Set:
        ++bind_stats.descriptor_sets;
        break;
    }
    if (draw.descriptor_bind != DescriptorBind::None && !draw.bind_pipeline && same_descriptors) {
        ++bind_stats.descriptor_repeats;
    }
    for (size_t i = 0; i < draw.push_constants.size(); ++i) {
        const std::span<const std::byte> bytes{draw.push_constants[i]};
        if (bytes.empty()) {
            continue;
        }
        ++bind_stats.push_constants;
        std::vector<std::byte>& previous{last.push_constants[i]};
        if (last.valid && !draw.bind_pipeline && same_bytes(previous, bytes)) {
            ++bind_stats.push_constant_repeats;
        }
        previous.assign(bytes.begin(), bytes.end());
    }
    bind_stats.mesh_push_constants += draw.mesh_push_constants;
    if (!last.valid || last.pass_serial != render_pass_serial) {
        flags |= DrawTraceFlag::FirstInPass;
    }
    last.valid = true;
    last.pipeline = draw.pipeline;
    last.shader_hashes = draw.shader_hashes;
    last.pass_serial = render_pass_serial;
    last.descriptors.assign(draw.descriptors.begin(), draw.descriptors.end());
    last_draw_flags = flags;
}

void Scheduler::WorkerThread(std::stop_token stop_token) {
    Common::SetCurrentThreadName("VulkanWorker");
    const Common::DkbCpuTrace::Registration trace_thread{Common::DkbCpuTrace::Role::VulkanWorker};
    Common::SetCurrentThreadPriority(Common::ThreadPriority::Critical);
    Common::SetCurrentThreadToPerformanceCores();
    if (Settings::values.pin_gpu_threads.GetValue()) {
        // Off the GPU front's and back's prime CPUs (eight-CPU, two-prime layout only).
        Common::PinCurrentThread(Common::PinnedRole::Helper);
    }

    const auto TryPopQueue{[this](auto& work) -> bool {
        if (work_queue.empty()) {
            return false;
        }

        work = std::move(work_queue.front());
        work_queue.pop();
        event_cv.notify_all();
        return true;
    }};

    while (!stop_token.stop_requested()) {
        std::unique_ptr<CommandChunk> work;

        {
            std::unique_lock lk{queue_mutex};

            // Wait for work.
            event_cv.wait(lk, stop_token, [&] {
                worker_waiting = !TryPopQueue(work);
                return !worker_waiting;
            });
            worker_waiting = false;

            // If we've been asked to stop, we're done.
            if (stop_token.stop_requested()) {
                return;
            }

            // Exchange lock ownership so that we take the execution lock before
            // the queue lock goes out of scope. This allows us to force execution
            // to complete in the next step.
            void(std::exchange(lk, std::unique_lock{execution_mutex}));

            // Perform the work, tracking whether the chunk was a submission
            // before executing.
            const bool has_submit = work->HasSubmit();
            work->ExecuteAll(current_cmdbuf, current_upload_cmdbuf);

            // If the chunk was a submission, reallocate the command buffer.
            if (has_submit) {
                AllocateWorkerCommandBuffer();
            }
        }

        {
            std::scoped_lock rl{reserve_mutex};

            // Recycle the chunk back to the reserve.
            chunk_reserve.emplace_back(std::move(work));
        }
    }
}

void Scheduler::AllocateWorkerCommandBuffer() {
    current_cmdbuf = vk::CommandBuffer(command_pool->Commit(), device.GetDispatchLoader());
    current_cmdbuf.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    });
    current_upload_cmdbuf = vk::CommandBuffer(command_pool->Commit(), device.GetDispatchLoader());
    current_upload_cmdbuf.Begin({
        .sType = VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO,
        .pNext = nullptr,
        .flags = VK_COMMAND_BUFFER_USAGE_ONE_TIME_SUBMIT_BIT,
        .pInheritanceInfo = nullptr,
    });
    if (trace_query_pool && !trace_gpu_failed) {
        TraceGpuSubmission();
    }
}

void Scheduler::TraceShader(u64 hash, u32 stage) {
    if (hash == 0) {
        return;
    }
    for (u32 i = 0; i < trace_work.num_shaders; ++i) {
        if (trace_work.shaders[i].hash == hash && trace_work.shaders[i].stage == stage) {
            return;
        }
    }
    if (trace_work.num_shaders == trace_work.shaders.size()) {
        ++trace_work.untracked_uses;
        return;
    }
    trace_work.shaders[trace_work.num_shaders++] = {hash, stage};
}

void Scheduler::TraceGraphicsPipeline(const std::array<u64, 6>& hashes) {
    const bool hang_watch = MasterSemaphore::HangWatchEnabled();
    if (!trace_query_pool && !hang_watch) {
        return;
    }
    Record([this, hashes, hang_watch](vk::CommandBuffer) {
        if (hang_watch) {
            std::string name;
            for (u32 stage = 0; stage < hashes.size(); ++stage) {
                if (hashes[stage] != 0) {
                    name += fmt::format("{}s{}:{:016x}", name.empty() ? "" : "+", stage,
                                        hashes[stage]);
                }
            }
            HangRecord(std::move(name));
        }
        if (!trace_gpu_recording) {
            return;
        }
        ++trace_work.draw_attempts;
        for (u32 stage = 0; stage < hashes.size(); ++stage) {
            TraceShader(hashes[stage], stage);
        }
    });
}

void Scheduler::TraceComputePipeline(u64 hash) {
    const bool hang_watch = MasterSemaphore::HangWatchEnabled();
    if (!trace_query_pool && !hang_watch) {
        return;
    }
    Record([this, hash, hang_watch](vk::CommandBuffer) {
        if (hang_watch) {
            HangRecord(fmt::format("s6:{:016x}", hash));
        }
        if (!trace_gpu_recording) {
            return;
        }
        ++trace_work.dispatch_attempts;
        TraceShader(hash, 6);
    });
}

void Scheduler::HangRecord(std::string pipeline) {
    if (hang_work.size() < 64 && std::ranges::find(hang_work, pipeline) == hang_work.end()) {
        hang_work.push_back(std::move(pipeline));
    }
}

// A stall the waits cannot report: the GPU tick stops while work is pending, or a waiter is
// stuck where no timeout reaches it. Logged once 5 s in, then every 15 s.
void Scheduler::HangWatchdog(std::stop_token token) {
    Common::SetCurrentThreadName("HangWatchdog");
    u64 last_gpu_tick = 0;
    auto last_change = std::chrono::steady_clock::now();
    auto next_report = last_change;
    while (!token.stop_requested()) {
        std::this_thread::sleep_for(std::chrono::seconds{1});
        master_semaphore->Refresh();
        const u64 gpu_tick = master_semaphore->KnownGpuTick();
        const u64 next_tick = master_semaphore->CurrentTick();
        const auto now = std::chrono::steady_clock::now();
        // Nothing submitted yet (the title is still loading): not a stall.
        if (gpu_tick != last_gpu_tick || next_tick <= 1) {
            last_gpu_tick = gpu_tick;
            last_change = now;
            continue;
        }
        if (now - last_change < std::chrono::seconds{5} || now < next_report) {
            continue;
        }
        next_report = now + std::chrono::seconds{15};
        bool worker_idle{};
        {
            std::scoped_lock lock{queue_mutex};
            worker_idle = worker_waiting && work_queue.empty();
        }
        const auto still = std::chrono::duration_cast<std::chrono::seconds>(now - last_change);
        // Ticks up to next_tick - 1 have been handed to the worker; the GPU being at
        // next_tick - 1 means every submission finished and the stall is on the CPU side.
        const bool gpu_pending = gpu_tick + 1 < next_tick;
        LOG_WARNING(Render_Vulkan,
                    "Hang watchdog: the GPU tick has been {} for {} s; next to record {}, worker "
                    "{}, {}",
                    gpu_tick, still.count(), next_tick,
                    worker_idle ? "idle with nothing queued" : "busy or with work queued",
                    gpu_pending ? "submitted GPU work is unfinished"
                                : "every submission finished (the stall is not on the GPU)");
        if (gpu_pending) {
            ReportStall(next_tick - 1, gpu_tick, next_tick, 0);
        }
    }
}

// The submissions the GPU has not finished, with the pipelines each was recorded with.
void Scheduler::ReportStall(u64 tick, u64 gpu_tick, u64 next_tick, u64 waited_s) {
    std::scoped_lock lock{hang_mutex};
    const u64 last_submitted = hang_submissions.empty() ? 0 : hang_submissions.back().tick;
    LOG_WARNING(Render_Vulkan,
                "Hang watch: waited {} s for GPU tick {}; the GPU is at tick {}, the last "
                "submitted tick is {}, the next to record is {}",
                waited_s, tick, gpu_tick, last_submitted, next_tick);
    if (waited_s > 3) {
        return;
    }
    for (const HangSubmission& submission : hang_submissions) {
        if (submission.tick <= gpu_tick) {
            continue;
        }
        LOG_WARNING(Render_Vulkan, "Hang watch: unfinished tick {} ({} pipelines): {}",
                    submission.tick, submission.pipelines.size(),
                    fmt::join(submission.pipelines, " "));
    }
}

void Scheduler::ReportWorkTimes() {
    const u32 count = trace_work_count;
    trace_work_count = 0;
    if (count == 0) {
        return;
    }
    struct Result {
        u64 timestamp;
        u64 available;
    };
    std::vector<Result> results(count * 2);
    const auto result = device.GetLogical().GetQueryResults(
        *trace_work_pool, 0, count * 2, results.size() * sizeof(Result), results.data(),
        sizeof(Result), VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
    if (result != VK_SUCCESS) {
        return;
    }
    struct Totals {
        double total_ms{};
        double max_ms{};
        u32 count{};
        std::array<u32, 3> max_size{};
    };
    std::map<std::pair<u64, u64>, Totals> by_shaders;
    std::array<Totals, static_cast<size_t>(GpuWorkRole::Count)> by_role{};
    // Draws by what changed before them (nothing, descriptors only, a pipeline with the same
    // shaders, one with new shaders, first draw of a pass) and by vertex count (up to 64, up to
    // 1024, more, indirect).
    std::array<std::array<Totals, 4>, 5> draw_classes{};
    const auto draw_class = [](DrawTraceFlag flags) -> size_t {
        if (True(flags & DrawTraceFlag::FirstInPass)) {
            return 4;
        }
        if (True(flags & DrawTraceFlag::PipelineBound)) {
            return True(flags & DrawTraceFlag::SameShaders) ? 2 : 3;
        }
        return True(flags & DrawTraceFlag::DescriptorsChanged) ? 1 : 0;
    };
    const auto vertex_bucket = [](u32 vertices) -> size_t {
        return vertices == 0 ? 3 : vertices <= 64 ? 0 : vertices <= 1024 ? 1 : 2;
    };
    const auto is_draw = [](const WorkTrace& item) {
        return item.role == GpuWorkRole::Generic && True(item.flags & DrawTraceFlag::Draw);
    };
    double total_ms{};
    for (u32 i = 0; i < count; ++i) {
        if (results[i * 2].available == 0 || results[i * 2 + 1].available == 0) {
            continue;
        }
        const double ms = static_cast<double>(Common::DkbFrameTrace::TimestampDelta(
                              results[i * 2].timestamp, results[i * 2 + 1].timestamp,
                              trace_timestamp_bits)) *
                          trace_timestamp_period / 1e6;
        const WorkTrace& item = trace_work_items[i];
        const auto add = [&](Totals& totals) {
            totals.total_ms += ms;
            ++totals.count;
            if (ms > totals.max_ms) {
                totals.max_ms = ms;
                totals.max_size = item.size;
            }
        };
        add(by_shaders[{item.hash, item.fragment_hash}]);
        add(by_role[static_cast<size_t>(item.role)]);
        if (is_draw(item)) {
            Totals& cell{draw_classes[draw_class(item.flags)][vertex_bucket(item.size[0])]};
            cell.total_ms += ms;
            ++cell.count;
        }
        total_ms += ms;
    }
    std::vector<std::pair<std::pair<u64, u64>, Totals>> sorted(by_shaders.begin(),
                                                               by_shaders.end());
    std::ranges::sort(sorted, std::greater<>{},
                      [](const auto& entry) { return entry.second.total_ms; });
    if (sorted.size() > 8) {
        sorted.resize(8);
    }
    std::string slowest;
    for (const auto& [shaders, totals] : sorted) {
        const auto& [hash, fragment_hash] = shaders;
        slowest += fragment_hash == 0
                       ? fmt::format(" s6:{:016x}", hash)
                       : fmt::format(" s1:{:016x}+s5:{:016x}", hash, fragment_hash);
        slowest += fmt::format("={:.3f}ms/{}x(max {:.3f}ms size {}x{}x{})", totals.total_ms,
                               totals.count, totals.max_ms, totals.max_size[0],
                               totals.max_size[1], totals.max_size[2]);
    }
    LOG_INFO(Render_Vulkan,
             "DKB gpu_work renderer_frame={} timed={} timed_sum_ms={:.3f} slowest:{}",
             trace_sample_frame, count, total_ms, slowest);
    static constexpr std::array<const char*, 5> class_names{
        "nothing", "descriptors", "same_shaders", "new_shaders", "pass_first"};
    std::string classes;
    u32 class_draws{};
    for (size_t index = 0; index < draw_classes.size(); ++index) {
        classes += fmt::format(" {}=", class_names[index]);
        for (size_t bucket = 0; bucket < draw_classes[index].size(); ++bucket) {
            const Totals& cell{draw_classes[index][bucket]};
            classes +=
                fmt::format("{}{}x/{:.3f}ms", bucket == 0 ? "" : ",", cell.count, cell.total_ms);
            class_draws += cell.count;
        }
    }
    if (class_draws != 0) {
        LOG_INFO(Render_Vulkan,
                 "DKB draw_class renderer_frame={} timed_draws={}{} (cells: up to 64 vertices, "
                 "up to 1024, more, indirect)",
                 trace_sample_frame, class_draws, classes);
    }
    // Runs of draws with the same shaders, in recording order; any other timed item or a new
    // submission ends a run. Draws without a result still count here.
    struct Runs {
        u32 draws{};
        u32 runs{};
        u32 longest{};
    };
    std::map<std::pair<u64, u64>, Runs> runs;
    std::pair<u64, u64> run_shaders{};
    u32 run_length{};
    u16 run_submission{};
    u32 run_draws{};
    u32 total_runs{};
    const auto close_run = [&] {
        if (run_length == 0) {
            return;
        }
        Runs& entry{runs[run_shaders]};
        ++entry.runs;
        entry.longest = (std::max)(entry.longest, run_length);
        ++total_runs;
        run_length = 0;
    };
    for (u32 i = 0; i < count; ++i) {
        const WorkTrace& item = trace_work_items[i];
        if (!is_draw(item)) {
            close_run();
            continue;
        }
        const std::pair<u64, u64> shaders{item.hash, item.fragment_hash};
        if (shaders != run_shaders || item.submission != run_submission) {
            close_run();
        }
        run_shaders = shaders;
        run_submission = item.submission;
        ++run_length;
        ++runs[shaders].draws;
        ++run_draws;
    }
    close_run();
    if (run_draws != 0) {
        std::vector<std::pair<std::pair<u64, u64>, Runs>> top(runs.begin(), runs.end());
        std::ranges::sort(top, std::greater<>{},
                          [](const auto& entry) { return entry.second.draws; });
        if (top.size() > 4) {
            top.resize(4);
        }
        std::string top_text;
        for (const auto& [shaders, entry] : top) {
            top_text +=
                fmt::format(" s1:{:016x}+s5:{:016x}=draws:{},runs:{},longest:{}", shaders.first,
                            shaders.second, entry.draws, entry.runs, entry.longest);
        }
        LOG_INFO(Render_Vulkan, "DKB draw_runs renderer_frame={} draws={} runs={} pairs={} top:{}",
                 trace_sample_frame, run_draws, total_runs, runs.size(), top_text);
    }
    const auto role = [&](GpuWorkRole which) -> const Totals& {
        return by_role[static_cast<size_t>(which)];
    };
    const Totals& draws = role(GpuWorkRole::MeshDraw);
    double expand_ms{};
    u32 expand_items{};
    for (const GpuWorkRole which : {GpuWorkRole::Task, GpuWorkRole::Distribution,
                                    GpuWorkRole::MeshIndirect, GpuWorkRole::MeshDirect}) {
        expand_ms += role(which).total_ms;
        expand_items += role(which).count;
    }
    if (expand_items == 0 && draws.count == 0) {
        return;
    }
    // Raw timestamp time; on tiling drivers a timestamp inside a render pass can land before
    // the draw's pixels are done, so the draw time is a lower bound.
    const auto text = [](const Totals& totals) {
        return fmt::format("{:.3f}ms/{}x", totals.total_ms, totals.count);
    };
    LOG_INFO(Render_Vulkan,
             "DKB mesh_work renderer_frame={} expand_ms={:.3f} expand_items={} draw_ms={:.3f} "
             "draw_items={} task={} distribution={} mesh_indirect={} mesh_direct={} draws={}",
             trace_sample_frame, expand_ms, expand_items, draws.total_ms, draws.count,
             text(role(GpuWorkRole::Task)), text(role(GpuWorkRole::Distribution)),
             text(role(GpuWorkRole::MeshIndirect)), text(role(GpuWorkRole::MeshDirect)),
             text(draws));
}

void Scheduler::TraceGpuSubmission() {
    if (trace_gpu_pending) {
        master_semaphore->Refresh();
        if (!master_semaphore->IsFree(trace_gpu_tick)) {
            return;
        }
        struct Result {
            u64 timestamp;
            u64 available;
        };
        std::array<Result, TraceMaxSubmissions * 2> results{};
        const auto result = device.GetLogical().GetQueryResults(
            *trace_query_pool, 0, trace_gpu_count * 2, trace_gpu_count * 2 * sizeof(Result),
            results.data(), sizeof(Result),
            VK_QUERY_RESULT_64_BIT | VK_QUERY_RESULT_WITH_AVAILABILITY_BIT);
        if (result == VK_NOT_READY) {
            return;
        }
        if (result != VK_SUCCESS) {
            LOG_WARNING(Render_Vulkan, "DKB gpu_timestamp disabled: query result {}",
                        static_cast<int>(result));
            trace_gpu_failed = true;
            return;
        }
        double total_ms{};
        std::array<std::pair<double, u32>, 4> slowest{};
        for (u32 i = 0; i < trace_gpu_count * 2; i += 2) {
            if (results[i].available == 0 || results[i + 1].available == 0) {
                return;
            }
            const auto ticks = Common::DkbFrameTrace::TimestampDelta(
                results[i].timestamp, results[i + 1].timestamp, trace_timestamp_bits);
            const double duration_ms = static_cast<double>(ticks) * trace_timestamp_period / 1e6;
            total_ms += duration_ms;
            if (duration_ms >= 10.0 && duration_ms > slowest.back().first) {
                slowest.back() = {duration_ms, i / 2};
                std::ranges::sort(slowest, std::greater<>{});
            }
        }
        const double span_ms = trace_gpu_skipped == 0
            ? static_cast<double>(Common::DkbFrameTrace::TimestampDelta(
                  results[0].timestamp, results[trace_gpu_count * 2 - 1].timestamp,
                  trace_timestamp_bits)) * trace_timestamp_period / 1e6
            : -1.0;
        LOG_INFO(Render_Vulkan,
                 "DKB gpu_frame renderer_frame={} last_submission_tick={} "
                 "gpu_frame_span_ms={:.3f} gpu_submission_sum_ms={:.3f} "
                 "measured_submissions={} dropped_submissions={} "
                 "valid_bits={} period_ns={} first_ticks={} host_ns={}",
                 trace_sample_frame, trace_gpu_tick, span_ms, total_ms, trace_gpu_count,
                 trace_gpu_skipped, trace_timestamp_bits, trace_timestamp_period,
                 results[0].timestamp, trace_first_host_ns);
        for (const auto& [duration_ms, index] : slowest) {
            if (duration_ms < 10.0) {
                continue;
            }
            const auto& work = trace_submissions[index];
            std::string shaders;
            for (u32 i = 0; i < work.num_shaders; ++i) {
                const auto& shader = work.shaders[i];
                shaders += fmt::format("{}s{}:{:016x}", shaders.empty() ? "" : ",",
                                       shader.stage, shader.hash);
            }
            LOG_INFO(Render_Vulkan,
                     "DKB gpu_submission renderer_frame={} tick={} gpu_ms={:.3f} "
                     "draw_attempts={} dispatch_attempts={} shaders={} untracked_uses={}",
                     trace_sample_frame, work.tick, duration_ms, work.draw_attempts,
                     work.dispatch_attempts, shaders, work.untracked_uses);
        }
        ReportWorkTimes();
        trace_gpu_tick = 0;
        trace_first_host_ns = 0;
        trace_gpu_count = 0;
        trace_gpu_skipped = 0;
        trace_gpu_pending = false;
        trace_gpu_rate.next = std::chrono::steady_clock::now() + std::chrono::seconds{1};
    }
    if (!trace_gpu_sampling || trace_gpu_count == TraceMaxSubmissions) {
        return;
    }
    current_upload_cmdbuf.ResetQueryPool(*trace_query_pool, trace_gpu_count * 2, 2);
    if (trace_gpu_count == 0 && trace_work_pool) {
        // Draws are timed inside render passes, where queries cannot be reset.
        current_upload_cmdbuf.ResetQueryPool(*trace_work_pool, 0, TraceMaxWork * 2);
    }
    current_upload_cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT, *trace_query_pool,
                                        trace_gpu_count * 2);
    trace_gpu_recording = true;
}

u64 Scheduler::SubmitExecution(VkSemaphore signal_semaphore, VkSemaphore wait_semaphore) {
    if (uploads_pending) {
        // Keep the copies in the tick that protects their staging regions and buffer lifetimes.
        FlushUploads();
    }
    if (VideoCommon::Nx2Profile::Enabled()) {
        g_profile_submits.fetch_add(1, std::memory_order_relaxed);
        ReportSubmitCounts();
    }
    EndPendingOperations();
    InvalidateState();
    work_since_flush = 0;
    if (skip_push_constants_switch.Requested()) {
        vk::CommandWatch::SetSkipPushConstants(skip_push_constants_switch.On());
    }

    const u64 signal_value = master_semaphore->NextTick();
    RecordWithUploadBuffer([signal_semaphore, wait_semaphore, signal_value,
                            this](vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf) {
        static constexpr VkMemoryBarrier WRITE_BARRIER{
            .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
            .pNext = nullptr,
            .srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT,
            .dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT,
        };
        upload_cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, 0, WRITE_BARRIER);
        upload_cmdbuf.End();
        if (feed_trace) {
            ++feed_trace->submits;
            ReportFeedTrace();
        }
        bool trace_first_submission{};
        if (trace_gpu_recording) {
            cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *trace_query_pool,
                                 trace_gpu_count * 2 + 1);
            trace_gpu_tick = signal_value;
            trace_work.tick = signal_value;
            trace_submissions[trace_gpu_count] = trace_work;
            trace_first_submission = trace_gpu_count == 0;
            ++trace_gpu_count;
            trace_gpu_recording = false;
        } else if (trace_gpu_sampling) {
            ++trace_gpu_skipped;
        }
        if (trace_query_pool) {
            trace_work = {};
        }
        cmdbuf.End();

        if (MasterSemaphore::HangWatchEnabled()) {
            if (wait_semaphore != VK_NULL_HANDLE) {
                hang_work.insert(hang_work.begin(), "waits-on-semaphore");
            }
            std::scoped_lock hang_lock{hang_mutex};
            hang_submissions.push_back({signal_value, std::move(hang_work)});
            hang_work.clear();
            if (hang_submissions.size() > 64) {
                hang_submissions.pop_front();
            }
        }

        if (on_submit) {
            on_submit();
        }

        std::scoped_lock lock{submit_mutex};
        switch (const VkResult result = master_semaphore->SubmitQueue(
                    cmdbuf, upload_cmdbuf, signal_semaphore, wait_semaphore, signal_value)) {
        case VK_SUCCESS:
            // Log successful queue submission
            if (GPU::Logging::IsActive() &&
                Settings::values.gpu_log_vulkan_calls.GetValue()) {
                GPU::Logging::GPULogger::GetInstance().LogVulkanCall(
                    "vkQueueSubmit", "", VK_SUCCESS);
            }
            break;
        case VK_ERROR_DEVICE_LOST:
            device.ReportLoss();
            [[fallthrough]];
        default:
            vk::Check(result);
            break;
        }
        if (trace_first_submission) {
            // The GPU starts the sample's first timestamp after this: pairs ticks with host time.
            trace_first_host_ns =
                static_cast<u64>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now().time_since_epoch())
                                     .count());
        }
        if (trace_frame_end != 0) {
            if (trace_gpu_sampling) {
                trace_gpu_pending = true;
                trace_gpu_sampling = false;
            }
            if (trace_query_pool && !trace_gpu_failed && !trace_gpu_pending &&
                trace_gpu_rate.Ready(std::chrono::steady_clock::now())) {
                trace_sample_frame = trace_frame_end + 1;
                trace_gpu_sampling = true;
            }
            trace_frame_end = 0;
        }
    });
    chunk->MarkSubmit();
    DispatchWork();
    return signal_value;
}

void Scheduler::AllocateNewContext() {
    // Enable counters once again. These are disabled when a command buffer is finished.
}

void Scheduler::InvalidateState() {
    ++recording_epoch;
    state.graphics_pipeline = nullptr;
    state.rescaling_defined = false;
    state.descriptor_buffer_bound = false;
    state_tracker.InvalidateCommandBufferState();
}

void Scheduler::EndPendingOperations() {
    // Pause, don't reset: a submission can land between a guest's counter reset and its report,
    // and resetting here would drop the samples counted so far (the report then reads too low).
    query_cache->CounterClose(VideoCommon::QueryType::ZPassPixelCount64);
    EndRenderPass();
}

void Scheduler::EndRenderPass()
    {
        RealizeDeferredClear();
        if (!state.renderpass) {
            return;
        }
        ++recording_epoch;
        fragment_barrier.Reset();
        render_pass_has_stores = false;
        ++render_pass_serial;

        query_cache->CounterClose(VideoCommon::QueryType::StreamingByteCount);

        // Log render pass end
        if (GPU::Logging::IsActive() &&
            Settings::values.gpu_log_vulkan_calls.GetValue()) {
            GPU::Logging::GPULogger::GetInstance().LogRenderPassEnd();
        }

        query_cache->CounterEnable(VideoCommon::QueryType::ZPassPixelCount64, false);
        query_cache->NotifySegment(false);

        Record([this, num_images = num_renderpass_images, images = renderpass_images,
                ranges = renderpass_image_ranges,
                has_transform_feedback = device.IsExtTransformFeedbackSupported(),
                has_resolve = render_pass_has_resolve](vk::CommandBuffer cmdbuf) {
            // The barrier below covers the pass's attachments, not its resolve attachments.
            const bool covers_pass_ends = vk::CommandWatch::Active() && !has_resolve &&
                                          dispatch_barriers.PassEndsCovered(
                                              vk::CommandWatch::ThreadCounts().render_pass_ends);
            std::array<VkImageMemoryBarrier, 9> barriers;
            for (size_t i = 0; i < num_images; ++i) {
                const VkImageSubresourceRange& range = ranges[i];
                const bool is_color = (range.aspectMask & VK_IMAGE_ASPECT_COLOR_BIT) != 0;
                const bool is_depth_stencil = (range.aspectMask
                                              & (VK_IMAGE_ASPECT_DEPTH_BIT
                                                 | VK_IMAGE_ASPECT_STENCIL_BIT)) !=0;

                VkAccessFlags src_access = 0;

                if (is_color)
                    src_access |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT;
                else if (is_depth_stencil)
                    src_access |= VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;
                else
                    src_access |= VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                                  | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT;

                barriers[i] = VkImageMemoryBarrier{
                        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
                        .pNext = nullptr,
                        .srcAccessMask = src_access,
                        .dstAccessMask = VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT
                                         | VK_ACCESS_COLOR_ATTACHMENT_READ_BIT
                                         | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT
                                         | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_READ_BIT
                                         | VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT,
                        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
                        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
                        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
                        .image = images[i],
                        .subresourceRange = range,
                };
            }
            cmdbuf.EndRenderPass();
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_EARLY_FRAGMENT_TESTS_BIT | VK_PIPELINE_STAGE_LATE_FRAGMENT_TESTS_BIT |
                                   VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT, vk::PIPELINE_STAGE_GRAPHICS_COMPUTE,
                                   0, nullptr, nullptr, vk::Span(barriers.data(), num_images));
            if (covers_pass_ends) {
                dispatch_barriers.CoverPassEnds(vk::CommandWatch::ThreadCounts().render_pass_ends);
            }
            if (has_transform_feedback) {
                static constexpr VkMemoryBarrier XFB_OUTPUT_BARRIER{
                    .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                    .pNext = nullptr,
                    .srcAccessMask = VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT,
                    .dstAccessMask = VK_ACCESS_VERTEX_ATTRIBUTE_READ_BIT | VK_ACCESS_TRANSFER_READ_BIT,
                };
                cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_TRANSFORM_FEEDBACK_BIT_EXT,
                                       VK_PIPELINE_STAGE_VERTEX_INPUT_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                                       0, XFB_OUTPUT_BARRIER);
            }
        });

        state.renderpass = VkRenderPass{};
        num_renderpass_images = 0;
    }


bool Scheduler::FeedTraceEnabled() {
    static const bool enabled = [] {
        const char* const value = std::getenv("EDEN_NX2_GPU_FEED_TRACE");
        return value != nullptr && std::strcmp(value, "1") == 0;
    }();
    return enabled;
}

namespace {
DispatchBarrierCounts WatchedCounts() {
    const vk::CommandWatch::Counts& counts = vk::CommandWatch::ThreadCounts();
    return {
        .render_pass_ends = counts.render_pass_ends,
        .transfers = counts.transfers,
        .transform_feedback_ends = counts.transform_feedback_ends,
    };
}
} // Anonymous namespace

bool Scheduler::NarrowDispatchBarrier() {
    return narrow_dispatch_barrier_switch.On() && vk::CommandWatch::Active();
}

void Scheduler::RecordDispatchBarrier(vk::CommandBuffer cmdbuf, bool indirect, bool narrow) {
    const bool watched = vk::CommandWatch::Active();
    const DispatchBarrierCounts now = watched ? WatchedCounts() : DispatchBarrierCounts{};
    const DispatchBarrierWrites pending = dispatch_barriers.Pending(now);
    const DispatchBarrierMasks masks =
        narrow && watched
            ? Vulkan::NarrowDispatchBarrier(pending, device.IsExtTransformFeedbackSupported())
            : FULL_DISPATCH_BARRIER;
    const VkMemoryBarrier barrier{
        .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = masks.src_access,
        .dstAccessMask = masks.dst_access,
    };
    cmdbuf.PipelineBarrier(masks.src_stages, masks.dst_stages, 0, barrier);
    if (!watched) {
        return;
    }
    if (feed_trace) {
        FeedTrace& trace = *feed_trace;
        trace.narrowed += narrow ? 1 : 0;
        const vk::CommandWatch::Counts& counts = vk::CommandWatch::ThreadCounts();
        const vk::CommandWatch::Counts& last = trace.at_dispatch_barrier;
        const bool pass_ends = counts.render_pass_ends != last.render_pass_ends;
        const u32 preceded_by = (pass_ends && !pending.attachments ? 1U : 0U) |
                                (pending.attachments ? 2U : 0U) |
                                (counts.transfers != last.transfers ? 4U : 0U) |
                                (pending.transform_feedback ? 8U : 0U) |
                                (counts.draws != last.draws ? 16U : 0U) |
                                (counts.dispatches != last.dispatches ? 32U : 0U);
        ++trace.preceded_by[preceded_by];
        ++trace.dispatch_barriers;
        trace.indirect_dispatch_barriers += indirect ? 1 : 0;
        trace.need_attachments += pending.attachments ? 1 : 0;
        trace.need_transfers += pending.transfers ? 1 : 0;
        trace.need_transform_feedback += pending.transform_feedback ? 1 : 0;
        trace.at_dispatch_barrier = counts;
    }
    dispatch_barriers.Cover(now);
}

void Scheduler::ReportFeedTrace() {
    FeedTrace& trace = *feed_trace;
    const auto now = std::chrono::steady_clock::now();
    if (now - trace.last_report < std::chrono::seconds{1}) {
        return;
    }
    const double seconds = std::chrono::duration<double>(now - trace.last_report).count();
    trace.last_report = now;
    const vk::CommandWatch::Counts& counts = vk::CommandWatch::ThreadCounts();
    const vk::CommandWatch::Counts& last = trace.reported;
    LOG_INFO(Render_Vulkan,
             "GPU feed {:.2f} s: submits={} passes={} (all {}) draws={} dispatches={} (guest {}) "
             "barriers={} pipeline_binds={} push_constants={} repeats={} skipped={} "
             "transfers={}",
             seconds, trace.submits, trace.scheduler_passes,
             counts.render_pass_ends - last.render_pass_ends, counts.draws - last.draws,
             counts.dispatches - last.dispatches, trace.dispatch_barriers,
             counts.barriers - last.barriers, counts.pipeline_binds - last.pipeline_binds,
             counts.push_constants - last.push_constants,
             counts.push_constant_repeats - last.push_constant_repeats,
             counts.push_constants_skipped - last.push_constants_skipped,
             counts.transfers - last.transfers);

    // Preceding work by kind: P covered pass end, A uncovered pass end, T transfer,
    // X transform feedback, G draw, D dispatch, '-' nothing.
    std::array<std::pair<u64, u32>, 1U << FeedTrace::NumKinds> kinds{};
    for (u32 i = 0; i < kinds.size(); ++i) {
        kinds[i] = {trace.preceded_by[i], i};
    }
    std::ranges::sort(kinds, std::greater{});
    std::string preceded;
    for (const auto& [count, bits] : kinds) {
        if (count == 0 || preceded.size() > 160) {
            break;
        }
        std::string name;
        for (u32 bit = 0; bit < FeedTrace::NumKinds; ++bit) {
            if ((bits & (1U << bit)) != 0) {
                name += "PATXGD"[bit];
            }
        }
        preceded += fmt::format(" {}={}", name.empty() ? "-" : name, count);
    }
    LOG_INFO(Render_Vulkan,
             "GPU feed dispatch barriers: {} (indirect {}, narrowed {}) must cover: attachment "
             "writes {}, transfer writes {}, transform feedback {}; preceded by:{}",
             trace.dispatch_barriers, trace.indirect_dispatch_barriers, trace.narrowed,
             trace.need_attachments, trace.need_transfers, trace.need_transform_feedback,
             preceded);

    std::string sites;
    u32 listed = 0;
    for (const vk::CommandWatch::TransferSite& site : vk::CommandWatch::TakeTransferSites()) {
        if (listed++ == 16) {
            break;
        }
        std::string_view file{site.file};
        if (const size_t at = file.rfind("src/"); at != std::string_view::npos) {
            file.remove_prefix(at + 4);
        }
        sites += fmt::format(" {}:{} {} n={} {}{}", file, site.line,
                             vk::CommandWatch::TransferName(site.kind), site.count, site.amount,
                             vk::CommandWatch::WritesBuffer(site.kind) ? "B" : "tx");
    }
    LOG_INFO(Render_Vulkan, "GPU feed transfers by site:{}", sites.empty() ? " none" : sites);

    trace.reported = counts;
    trace.submits = 0;
    trace.scheduler_passes = 0;
    trace.dispatch_barriers = 0;
    trace.indirect_dispatch_barriers = 0;
    trace.need_attachments = 0;
    trace.need_transfers = 0;
    trace.need_transform_feedback = 0;
    trace.narrowed = 0;
    trace.preceded_by = {};
}

void Scheduler::AcquireNewChunk() {
    std::scoped_lock rl{reserve_mutex};

    if (chunk_reserve.empty()) {
        // If we don't have anything reserved, we need to make a new chunk.
        chunk = std::make_unique<CommandChunk>();
    } else {
        // Otherwise, we can just take from the reserve.
        chunk = std::move(chunk_reserve.back());
        chunk_reserve.pop_back();
    }
}

} // namespace Vulkan
