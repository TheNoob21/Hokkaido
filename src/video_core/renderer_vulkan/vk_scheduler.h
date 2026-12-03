// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

// SPDX-FileCopyrightText: Copyright 2019 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <string>
#include <memory>
#include <thread>
#include <utility>
#include <queue>
#include <source_location>
#include <span>
#include <vector>

#include "common/alignment.h"
#include "common/common_funcs.h"
#include "common/common_types.h"
#include "common/dkb_frame_trace.h"
#include "common/logging.h"
#include "common/polyfill_thread.h"
#include "common/settings.h"
#include "video_core/gpu_split.h"
#include "video_core/renderer_vulkan/dispatch_barrier.h"
#include "video_core/renderer_vulkan/fragment_barrier_state.h"
#include "video_core/renderer_vulkan/mesh_batch.h"
#include "video_core/renderer_vulkan/runtime_switch.h"
#include "video_core/renderer_vulkan/vk_master_semaphore.h"
#include "video_core/vulkan_common/vulkan_command_watch.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace VideoCommon {
template <typename Trait>
class QueryCacheBase;
}

namespace Vulkan {

class CommandPool;
class Device;
class Framebuffer;
class GraphicsPipeline;
class StateTracker;
class UploadBatch;

struct QueryCacheParams;

/// What a timed item of the GPU work trace is: mesh emulation's dispatches and draws by role.
enum class GpuWorkRole : u8 {
    Generic,
    Task,         ///< task program dispatch
    Distribution, ///< distribution pass after a task dispatch
    MeshIndirect, ///< mesh program dispatch after a task, as many workgroups as the tasks asked
    MeshDirect,   ///< mesh program dispatch without a task
    MeshDraw,     ///< draw of the emulation's output
    Count,
};

/// What changed before a timed draw of the GPU work trace, summed in the DKB draw_class line.
enum class DrawTraceFlag : u8 {
    None = 0,
    Draw = 1 << 0,               ///< a graphics draw
    PipelineBound = 1 << 1,      ///< its pipeline was bound
    SameShaders = 1 << 2,        ///< the bound pipeline has the previous draw's shaders
    DescriptorsChanged = 1 << 3, ///< its descriptor payload differs from the previous draw's
    FirstInPass = 1 << 4,        ///< the first draw of its render pass
};
DECLARE_ENUM_FLAG_OPERATORS(DrawTraceFlag)

/// How a draw's descriptors reach the command buffer.
enum class DescriptorBind : u8 {
    None,         ///< nothing bound (no descriptors, or the bound set still matches)
    Push,         ///< push descriptor
    BufferOffset, ///< descriptor buffer offset
    Set,          ///< descriptor set
};

/// The scheduler abstracts command buffer and fence management with an interface that's able to do
/// OpenGL-like operations on Vulkan command buffers.
class Scheduler {
public:
    explicit Scheduler(const Device& device, StateTracker& state_tracker);
    ~Scheduler();

    /// Sends the current execution context to the GPU.
    u64 Flush(VkSemaphore signal_semaphore = {}, VkSemaphore wait_semaphore = {},
              std::source_location location = std::source_location::current());

    /// Sends the current execution context to the GPU and waits for it to complete.
    void Finish(VkSemaphore signal_semaphore = {}, VkSemaphore wait_semaphore = {},
                std::source_location location = std::source_location::current());

    /// On the split GPU thread, a fence or a command list copy submits only if the last
    /// submission is older than a window (EDEN_NX2_FENCE_FLUSH_US, default 500 us, 0 submits at
    /// once); otherwise it goes with the next one. The back submits deferred work before it
    /// sleeps and when another thread asks (WaitSubmitted). True when the flush was deferred.
    bool DeferFlush();
    /// Submits deferred work (the split's back, from its idle hook).
    void FlushDeferred();

    /// Starvation-aware submission. The owner thread at every draw, clear and dispatch
    /// (RasterizerVulkan::FlushWork): counts the work recorded since the last submission, and
    /// once it is 200 us old or 32 commands long, submits it at once when the host GPU has
    /// finished everything submitted (it idles otherwise until the next flush site).
    void NoteWork();
    /// The split's back before it sleeps (its idle hook): FlushDeferred, then submits what is
    /// recorded when the host GPU has nothing left to run.
    void OnBackIdle();
    /// The owner thread, in order after what the front sent before it waited for the GPU's copy
    /// of a command list (`tick`): submits that tick if it is not yet, and what was recorded
    /// since, so the host GPU runs on into that work instead of idling until the front goes on.
    void OnFrontListWait(u64 tick);

    /// Threads other than the split's back: waits until tick is submitted, asking the back to
    /// submit deferred work (logged every 2 s while it waits). False only when the back thread
    /// is not running, so nothing will submit it: the caller then submits it itself.
    bool WaitSubmitted(u64 tick);
    /// Whether everything up to tick has been handed to the worker for submission.
    [[nodiscard]] bool IsSubmitted(u64 tick) const noexcept {
        return tick < master_semaphore->CurrentTick();
    }

    /// Waits for the worker thread to finish executing everything. After this function returns it's
    /// safe to touch worker resources.
    void WaitWorker();

    void MarkFrameEnd(u64 frame);
    void TraceGraphicsPipeline(const std::array<u64, 6>& hashes);
    void TraceComputePipeline(u64 hash);
    /// Worker thread, inside a recorded command: timestamps one draw or dispatch of a sampled
    /// submission. A draw passes its vertex and fragment hashes, a dispatch its compute hash.
    /// Mesh emulation work also passes its role, summed per role in the DKB mesh_work line.
    /// Draws pass what changed before them, summed in the DKB draw_class and draw_runs lines.
    template <typename Func>
    void TraceGpuWork(vk::CommandBuffer cmdbuf, u64 hash, u64 fragment_hash,
                      std::array<u32, 3> size, Func&& work, GpuWorkRole role = GpuWorkRole::Generic,
                      DrawTraceFlag flags = DrawTraceFlag::None) {
        if (!trace_gpu_recording || !trace_work_pool || trace_work_count == TraceMaxWork) {
            work();
            return;
        }
        const u32 query = trace_work_count * 2;
        trace_work_items[trace_work_count++] = {
            hash, fragment_hash, size, role, flags, static_cast<u16>(trace_gpu_count)};
        cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *trace_work_pool, query);
        work();
        cmdbuf.WriteTimestamp(VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT, *trace_work_pool, query + 1);
    }

    /// Sends currently recorded work to the worker thread.
    void DispatchWork();

    /// Requests to begin a renderpass.
    void RequestRenderpass(const Framebuffer* framebuffer,
                           std::source_location location = std::source_location::current());

    /// Defers a full-attachment color clear so it becomes the next render pass.
    bool DeferColorClear(const Framebuffer* framebuffer, u32 rt_slot, const VkClearValue& value);

    /// Defers a full depth/stencil clear so it becomes the next render pass.
    bool DeferDepthStencilClear(const Framebuffer* framebuffer, const VkClearValue& value);

    /// Realizes any pending deferred clear before its framebuffer can be moved or freed.
    void FlushDeferredClear();

    /// Requests the current execution context to be able to execute operations only allowed outside
    /// of a renderpass.
    void RequestOutsideRenderPassOperationContext(
        std::source_location location = std::source_location::current());

    void DeferFragmentBarrier() {
        fragment_barrier.Defer(state.renderpass != VK_NULL_HANDLE);
    }

    bool HasFragmentBarrier() const {
        return fragment_barrier.Pending();
    }

    void NoteRenderPassStores() {
        render_pass_has_stores = true;
    }

    bool RenderPassHasStores() const {
        return render_pass_has_stores;
    }

    /// Owner thread, before recording a guest dispatch: whether its barrier may be narrowed
    /// (EDEN_NX2_NARROW_DISPATCH_BARRIER=1, or EDEN_NX2_NARROW_DISPATCH_BARRIER_FILE=<path> while
    /// that file exists). Pass the answer to RecordDispatchBarrier.
    bool NarrowDispatchBarrier();

    /// Worker thread, inside a recorded command: the barrier before a guest dispatch. It makes
    /// every earlier write visible to the dispatch, and to its arguments when indirect. Narrowed,
    /// it names only the writes still pending.
    void RecordDispatchBarrier(vk::CommandBuffer cmdbuf, bool indirect, bool narrow = false);

    /// EDEN_NX2_GPU_FEED_TRACE=1: once a second, what the renderer fed the GPU (submissions,
    /// passes, draws, dispatches, barriers, push constants and their repeats), the writes each
    /// guest dispatch barrier had to cover, and the transfer commands by call site.
    static bool FeedTraceEnabled();

    /// A dispatch was recorded: the next render pass must see what it wrote.
    void NoteComputeWrites() {
        compute_writes_pending = true;
    }

    /// Returns true when a render pass is currently active in the scheduler state.
    bool IsRenderPassActive() const {
        return state.renderpass != VK_NULL_HANDLE;
    }

    /// Changes whenever a render pass begins or ends.
    u64 RenderPassSerial() const {
        return render_pass_serial;
    }

    /// Mesh emulation counters: an emulated draw with its expansion's dispatch count, before it
    /// ends the open render pass.
    void NoteMeshDraw(u32 dispatches) {
        mesh_runs.OnDraw(IsRenderPassActive(), render_pass_serial, mesh_stats);
        ++mesh_stats.draws;
        mesh_stats.dispatches += dispatches;
        mesh_stats.pass_breaks += IsRenderPassActive() ? 1 : 0;
    }

    /// Mesh emulation counters: the emulated draw requested its render pass.
    void NoteMeshDrawPass() {
        mesh_runs.OnDrawPass(render_pass_serial);
    }

    /// Mesh emulation counters since the last call (frame trace).
    MeshBatch::Stats TakeMeshStats() {
        return std::exchange(mesh_stats, {});
    }

    /// Frame trace: state binds recorded since the last TakeBindStats call.
    struct BindStats {
        u64 draws{};
        u64 pipeline_binds{};
        u64 pipeline_same_shaders{}; ///< the bound pipeline has the previous draw's shaders
        u64 pipeline_rebinds{};      ///< the previous draw's pipeline, bound again after a reset
        u64 push_descriptors{};
        u64 buffer_offsets{};
        u64 descriptor_sets{};
        u64 descriptor_repeats{}; ///< pipeline still bound and the previous draw's payload
        u64 push_constants{};
        u64 push_constant_repeats{}; ///< pipeline still bound and the previous draw's bytes
        u64 mesh_push_constants{};   ///< pushed by the mesh emulation's dispatches
        u64 vertex_buffer_binds{};
        u64 query_begins{};
    };

    /// One draw's binds as ConfigureDraw records them (frame trace).
    struct DrawBinds {
        const void* pipeline{};
        std::array<u64, 6> shader_hashes{};
        bool bind_pipeline{};
        DescriptorBind descriptor_bind{};
        std::span<const std::byte> descriptors;
        /// The bytes of each push constant call (rescaling words, down factor, render area),
        /// empty when it is not pushed.
        std::array<std::span<const std::byte>, 3> push_constants{};
        u32 mesh_push_constants{};
    };

    /// Frame trace, recording thread: counts a draw's binds and compares them with the previous
    /// draw's. It only counts; every bind is still recorded.
    void TraceDrawBinds(const DrawBinds& draw);

    /// What changed before the last draw TraceDrawBinds counted.
    [[nodiscard]] DrawTraceFlag LastDrawTraceFlags() const {
        return last_draw_flags;
    }

    /// Frame trace, recording thread: the bind counters, for the buffer and query caches.
    BindStats& BindTrace() {
        return bind_stats;
    }

    /// Bind counters since the last call (frame trace).
    BindStats TakeBindStats() {
        return std::exchange(bind_stats, {});
    }

    /// The graphics pipeline bound in the current command buffer, if the scheduler knows it.
    const GraphicsPipeline* BoundGraphicsPipeline() const {
        return state.graphics_pipeline;
    }

    /// Update the pipeline to the current execution context.
    bool UpdateGraphicsPipeline(GraphicsPipeline* pipeline);

    /// Worker thread only: whether the bound graphics pipeline failed to build, so the draws
    /// recorded after it must be dropped instead of reaching the driver without a pipeline.
    void SetGraphicsPipelineMissing(bool missing) {
        graphics_pipeline_missing = missing;
    }
    [[nodiscard]] bool GraphicsPipelineMissing() const {
        return graphics_pipeline_missing;
    }

    /// Update the rescaling state. Returns true if the state has to be updated.
    bool UpdateRescaling(bool is_rescaling, bool mesh_layout);

    /// Returns true when the descriptor buffer chunk has to be bound into the command buffer.
    bool UpdateDescriptorBufferChunk(u32 descriptor_chunk);

    /// Invalidates current command buffer state except for render passes
    void InvalidateState();

    /// Assigns the query cache.
    void SetQueryCache(VideoCommon::QueryCacheBase<QueryCacheParams>& query_cache_) {
        query_cache = &query_cache_;
    }

    // Registers a callback to perform on queue submission.
    void RegisterOnSubmit(std::function<void()>&& func) {
        on_submit = std::move(func);
    }

    /// Consecutive in-order staging uploads share barriers until their destinations overlap,
    /// a source depends on a pending copy, or the batch is full. Call outside a render pass.
    void RecordUpload(VkBuffer src, VkBuffer dst, std::span<const VkBufferCopy> copies);

    /// Send work to a separate thread.
    template <typename T>
        requires std::is_invocable_v<T, vk::CommandBuffer, vk::CommandBuffer>
    void RecordWithUploadBuffer(T&& command) {
        if (VideoCommon::GpuSplit::check_owner) [[unlikely]] {
            VideoCommon::GpuSplit::CheckOwner("Scheduler::Record");
        }
        if (uploads_pending) {
            // Pending uploads precede every other recorded command, including upload-buffer work.
            FlushUploads();
        }
        ++record_serial;
        if (chunk->Record(command)) {
            return;
        }
        DispatchWork();
        (void)chunk->Record(command);
    }

    template <typename T>
        requires std::is_invocable_v<T, vk::CommandBuffer>
    void Record(T&& c) {
        this->RecordWithUploadBuffer(
            [command = std::move(c)](vk::CommandBuffer cmdbuf, vk::CommandBuffer) {
                command(cmdbuf);
            });
    }

    /// Whether anything was recorded since the last Flush or Finish, or waits to be: batched
    /// uploads and a deferred clear reach the command buffer only at the next record or submit.
    [[nodiscard]] bool RecordedSinceSubmit() const noexcept {
        return record_serial != submitted_serial || uploads_pending ||
               deferred_clear.framebuffer != nullptr;
    }
    /// Counts a flush skipped because nothing was recorded (GPU profile).
    static void CountSkippedFlush();

    /// Whether the recording thread submitted `tick` within 20 ms.
    [[nodiscard]] bool WaitForSubmission(u64 tick) const {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds{20};
        while (tick >= master_semaphore->CurrentTick()) {
            if (std::chrono::steady_clock::now() >= deadline) {
                return false;
            }
            std::this_thread::sleep_for(std::chrono::microseconds{100});
        }
        return true;
    }

    /// Returns the current command buffer tick.
    [[nodiscard]] u64 CurrentTick() const noexcept {
        return master_semaphore->CurrentTick();
    }

    /// Changes whenever recorded command buffer state may have been reset (InvalidateState, the
    /// end of a render pass), so a binding recorded at the same epoch is still bound.
    [[nodiscard]] u64 RecordingEpoch() const noexcept {
        return recording_epoch;
    }

    /// Returns true when a tick has been triggered by the GPU.
    [[nodiscard]] bool IsFree(u64 tick) const noexcept {
        return master_semaphore->IsFree(tick);
    }

    /// Waits for the given GPU tick, optionally pacing frames. Threads other than the one that
    /// records (the async present thread) pass may_flush = false: flushing from there records
    /// into the current chunk while that thread does (corrupt command buffers, crashes). They
    /// wait for the recording thread to submit the tick instead, and give up after 20 ms (it may
    /// be waiting for them).
    void Wait(u64 tick, double target_fps = 0.0, bool may_flush = true) {
        const bool trace = Common::DkbFrameTrace::Enabled() && target_fps > 0.0;
        const auto trace_start = trace ? std::chrono::steady_clock::now()
                                       : std::chrono::steady_clock::time_point{};
        if (tick > 0 && (may_flush || WaitForSubmission(tick))) {
            if (tick >= master_semaphore->CurrentTick()) {
                Flush();
            }
            master_semaphore->Wait(tick);
        }
        const auto trace_waited = trace ? std::chrono::steady_clock::now()
                                        : std::chrono::steady_clock::time_point{};
        double trace_requested_ms{};
        double trace_sleep_ms{};
        double trace_slept_ms{};
        if (Settings::values.use_speed_limit.GetValue() && target_fps > 0.0) {
            auto now = std::chrono::steady_clock::now();
            if (last_target_fps != target_fps) {
                frame_interval = std::chrono::duration_cast<std::chrono::steady_clock::duration>(std::chrono::duration<double>(1.0 / target_fps));
                max_frame_count = static_cast<int>(0.1 * target_fps);
                last_target_fps = target_fps;
                frame_counter = 0;
                start_time = now;
            }
            frame_counter++;
            auto target_time = start_time + frame_interval * frame_counter;
            if (target_time >= now) {
                constexpr auto spin_tail = std::chrono::milliseconds(1);
                auto sleep_time = target_time - now;
                if (trace) {
                    trace_requested_ms =
                        std::chrono::duration<double, std::milli>(sleep_time).count();
                }
                if (sleep_time > spin_tail * 2) {
                    if (trace) {
                        trace_sleep_ms =
                            std::chrono::duration<double, std::milli>(sleep_time - spin_tail).count();
                    }
                    const auto sleep_start = trace ? std::chrono::steady_clock::now()
                                                   : std::chrono::steady_clock::time_point{};
                    std::this_thread::sleep_for(sleep_time - spin_tail);
                    if (trace) {
                        trace_slept_ms = std::chrono::duration<double, std::milli>(
                            std::chrono::steady_clock::now() - sleep_start).count();
                    }
                }
                while (std::chrono::steady_clock::now() < target_time) {
                    std::this_thread::yield();
                }
            } else if (frame_counter > max_frame_count) {
                frame_counter = 0;
                start_time = now;
            }
        }
        if (trace) {
            static thread_local Common::DkbFrameTrace::RateLimit rate;
            const auto end = std::chrono::steady_clock::now();
            if (rate.Ready(end)) {
                LOG_INFO(Render_Vulkan,
                         "DKB host_pace target_fps={} enabled={} may_flush={} "
                         "cpu_wait_wall_ms={:.3f} pace_requested_ms={:.3f} "
                         "sleep_requested_ms={:.3f} sleep_actual_wall_ms={:.3f} "
                         "pace_actual_wall_ms={:.3f}",
                         target_fps, Settings::values.use_speed_limit.GetValue(), may_flush,
                         std::chrono::duration<double, std::milli>(trace_waited - trace_start).count(),
                         trace_requested_ms, trace_sleep_ms, trace_slept_ms,
                         std::chrono::duration<double, std::milli>(end - trace_waited).count());
            }
        }
    }

    /// Returns the master timeline semaphore.
    [[nodiscard]] MasterSemaphore& GetMasterSemaphore() const noexcept {
        return *master_semaphore;
    }

    std::mutex submit_mutex;

private:
    std::chrono::steady_clock::time_point last_flush{};
    bool flush_pending{};
    /// Starvation-aware submission (NoteWork): draws, clears and dispatches recorded since the
    /// last submission, when the first of them came, and the last host GPU tick read.
    u32 work_since_flush{};
    std::chrono::steady_clock::time_point first_work{};
    std::chrono::steady_clock::time_point last_starve_check{};
    /// Whether the host GPU finished everything submitted (reads its tick when not known yet).
    bool HostGpuIdle();
    u64 record_serial{};    ///< Commands recorded
    u64 submitted_serial{}; ///< record_serial at the last Flush or Finish

    class Command {
    public:
        virtual ~Command() = default;

        virtual void Execute(vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf) const = 0;

        Command* GetNext() const {
            return next;
        }

        void SetNext(Command* next_) {
            next = next_;
        }

    private:
        Command* next = nullptr;
    };

    template <typename T>
    class TypedCommand final : public Command {
    public:
        explicit TypedCommand(T&& command_) : command{std::move(command_)} {}
        ~TypedCommand() override = default;

        TypedCommand(TypedCommand&&) = delete;
        TypedCommand& operator=(TypedCommand&&) = delete;

        void Execute(vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf) const override {

            command(cmdbuf, upload_cmdbuf);
        }

    private:
        T command;
    };

    class CommandChunk final {
    public:
        void ExecuteAll(vk::CommandBuffer cmdbuf, vk::CommandBuffer upload_cmdbuf);

        template <typename T>
        bool Record(T& command) {
            using FuncType = TypedCommand<T>;
            static_assert(sizeof(FuncType) < sizeof(data), "Lambda is too large");

            command_offset = Common::AlignUp(command_offset, alignof(FuncType));
            if (command_offset > sizeof(data) - sizeof(FuncType)) {
                return false;
            }
            Command* const current_last = last;
            last = new (data.data() + command_offset) FuncType(std::move(command));

            if (current_last) {
                current_last->SetNext(last);
            } else {
                first = last;
            }
            command_offset += sizeof(FuncType);
            return true;
        }

        void MarkSubmit() {
            submit = true;
        }

        bool Empty() const {
            return command_offset == 0;
        }

        bool HasSubmit() const {
            return submit;
        }

    private:
        Command* first = nullptr;
        Command* last = nullptr;

        size_t command_offset = 0;
        bool submit = false;
        alignas(std::max_align_t) std::array<u8, 0x8000> data{};
    };

    struct State {
        VkRenderPass renderpass{};
        VkFramebuffer framebuffer{};
        VkExtent2D render_area = {0, 0};
        GraphicsPipeline* graphics_pipeline = nullptr;
        bool is_rescaling = false;
        bool rescaling_defined = false;
        bool mesh_layout = false;
        bool needs_state_enable_refresh = false;
        u32 descriptor_buffer_chunk = 0;
        bool descriptor_buffer_bound = false;
    };

    struct DeferredClear {
        const Framebuffer* framebuffer = nullptr;
        u32 color_clear_mask = 0;
        std::array<VkClearValue, 8> color_values{};
        bool depth_stencil = false;
        VkClearValue depth_stencil_value{};
    };

    /// Begins a render pass for the given framebuffer, optionally with clear values.
    void BeginRenderPassImpl(const Framebuffer* framebuffer, VkRenderPass renderpass,
                             const VkClearValue* clear_values, u32 clear_value_count);

    /// If a deferred clear is pending.
    void RealizeDeferredClear();

    void WorkerThread(std::stop_token stop_token);

    void AllocateWorkerCommandBuffer();

    void TraceGpuSubmission();
    void ReportWorkTimes();
    void TraceShader(u64 hash, u32 stage);

    u64 SubmitExecution(VkSemaphore signal_semaphore, VkSemaphore wait_semaphore);

    void AllocateNewContext();

    void EndPendingOperations();

    void EndRenderPass();

    void AcquireNewChunk();

    /// Worker thread: logs the GPU feed counters once a second.
    void ReportFeedTrace();

    const Device& device;
    StateTracker& state_tracker;

    std::unique_ptr<MasterSemaphore> master_semaphore;
    FragmentBarrierState fragment_barrier;
    bool render_pass_has_stores{};
    bool compute_writes_pending{};
    /// The open render pass also writes resolve attachments (the pass end barrier omits them).
    bool render_pass_has_resolve{};
    bool graphics_pipeline_missing{};
    u64 render_pass_serial{};
    MeshBatch::RunTracker mesh_runs;
    MeshBatch::Stats mesh_stats;
    /// Frame trace, recording thread: bind counters and the previous draw's binds.
    struct LastDrawBinds {
        bool valid{};
        const void* pipeline{}; ///< Compared only, never used
        std::array<u64, 6> shader_hashes{};
        u64 pass_serial{};
        std::vector<std::byte> descriptors;
        std::array<std::vector<std::byte>, 3> push_constants;
    };
    BindStats bind_stats;
    LastDrawBinds last_draw_binds;

    /// Worker thread: the writes a guest dispatch barrier must still cover.
    DispatchBarrierTracker dispatch_barriers;
    RuntimeSwitch narrow_dispatch_barrier_switch{"EDEN_NX2_NARROW_DISPATCH_BARRIER"};
    /// EDEN_NX2_SKIP_PUSH_CONST=1 (or _FILE=<path>): vk::CommandBuffer skips a push constant
    /// write of the bytes its range already holds in the command buffer.
    RuntimeSwitch skip_push_constants_switch{"EDEN_NX2_SKIP_PUSH_CONST"};
    /// Worker thread, EDEN_NX2_GPU_FEED_TRACE.
    struct FeedTrace {
        /// What happened since the previous guest dispatch barrier, one bit each: a covered
        /// render pass end, an uncovered one, a transfer, a transform feedback end, a draw, a
        /// dispatch.
        static constexpr u32 NumKinds = 6;
        std::chrono::steady_clock::time_point last_report{};
        vk::CommandWatch::Counts reported{};
        vk::CommandWatch::Counts at_dispatch_barrier{};
        u64 submits{};
        u64 scheduler_passes{};
        u64 dispatch_barriers{};
        u64 indirect_dispatch_barriers{};
        u64 need_attachments{};
        u64 need_transfers{};
        u64 need_transform_feedback{};
        u64 narrowed{};
        std::array<u64, 1U << NumKinds> preceded_by{};
    };
    std::unique_ptr<FeedTrace> feed_trace;
    DrawTraceFlag last_draw_flags{};
    std::unique_ptr<CommandPool> command_pool;

    std::unique_ptr<UploadBatch> upload_batch;
    bool uploads_pending{};
    /// Records pending uploads before another command, worker handoff, or submission tick.
    void FlushUploads();

    vk::QueryPool trace_query_pool;
    static constexpr u32 TraceMaxSubmissions = 512;
    struct SubmissionTrace {
        struct ShaderUse {
            u64 hash{};
            u32 stage{};
        };
        u64 tick{};
        u32 draw_attempts{};
        u32 dispatch_attempts{};
        u32 num_shaders{};
        u32 untracked_uses{};
        std::array<ShaderUse, 32> shaders{};
    };
    SubmissionTrace trace_work;
    std::vector<SubmissionTrace> trace_submissions;
    /// EDEN_NX2_HANG_WATCH: pipelines recorded into the last submissions, for a stalled wait.
    struct HangSubmission {
        u64 tick{};
        std::vector<std::string> pipelines;
    };
    void HangRecord(std::string pipeline);
    void ReportStall(u64 tick, u64 gpu_tick, u64 next_tick, u64 waited_s);
    std::vector<std::string> hang_work; ///< Worker thread: the submission being recorded
    std::mutex hang_mutex;
    std::deque<HangSubmission> hang_submissions;
    /// Logs when the GPU tick stops advancing while work is pending, whoever waits for it.
    void HangWatchdog(std::stop_token token);
    static constexpr u32 TraceMaxWork = 4096;
    struct WorkTrace {
        u64 hash{};
        u64 fragment_hash{};
        /// Dispatch grid, or vertex and instance counts of a draw; zero when indirect.
        std::array<u32, 3> size{};
        GpuWorkRole role{};
        DrawTraceFlag flags{};
        u16 submission{}; ///< Index of the sampled submission it was recorded in
    };
    vk::QueryPool trace_work_pool;
    std::vector<WorkTrace> trace_work_items;
    u32 trace_work_count{};
    Common::DkbFrameTrace::RateLimit trace_gpu_rate;
    u64 trace_gpu_tick{};
    /// Host monotonic time (ns) right after the sample's first submission was queued.
    u64 trace_first_host_ns{};
    u64 trace_frame_end{};
    u64 trace_sample_frame{};
    u32 trace_gpu_count{};
    u64 trace_gpu_skipped{};
    u32 trace_timestamp_bits{};
    float trace_timestamp_period{};
    bool trace_gpu_recording{};
    bool trace_gpu_sampling{};
    bool trace_gpu_pending{};
    bool trace_gpu_failed{};

    VideoCommon::QueryCacheBase<QueryCacheParams>* query_cache = nullptr;

    vk::CommandBuffer current_cmdbuf;
    vk::CommandBuffer current_upload_cmdbuf;

    DeferredClear deferred_clear;

    std::unique_ptr<CommandChunk> chunk;
    std::function<void()> on_submit;

    State state;
    u64 recording_epoch = 0;

    u32 num_renderpass_images = 0;
    std::array<VkImage, 9> renderpass_images{};
    std::array<VkImageSubresourceRange, 9> renderpass_image_ranges{};

    std::queue<std::unique_ptr<CommandChunk>> work_queue;
    std::vector<std::unique_ptr<CommandChunk>> chunk_reserve;
    std::mutex execution_mutex;
    std::mutex reserve_mutex;
    std::mutex queue_mutex;
    std::condition_variable_any event_cv;
    bool worker_waiting{}; ///< The worker is waiting for work (guarded by queue_mutex)
    std::jthread worker_thread;

    std::chrono::steady_clock::duration frame_interval{};
    std::chrono::steady_clock::time_point start_time{};
    double last_target_fps{};
    u64 max_frame_count{};
    u64 frame_counter{};

    std::jthread hang_watchdog; ///< Last: stops before the members it reads are destroyed
};

} // namespace Vulkan
