// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <atomic>
#include <source_location>
#include <vector>

#include "common/common_types.h"
#include "video_core/vulkan_common/vulkan.h"

/// Counts what vk::CommandBuffer records, per recording thread, for the GPU feed trace and the
/// dispatch barrier choice. Off unless the renderer turns it on: each counted command then pays
/// one relaxed load.
namespace Vulkan::vk::CommandWatch {

/// The transfer commands, as the copy trace names them.
enum class Transfer : u8 {
    CopyBuffer,
    CopyBufferToImage,
    CopyImageToBuffer,
    CopyImage,
    BlitImage,
    ResolveImage,
    ClearColorImage,
    FillBuffer,
    CopyQueryPoolResults,
    Count,
};

/// Commands this thread recorded while the watch was on. Never reset: users keep their own
/// copy and compare.
struct Counts {
    u64 render_pass_ends{};
    u64 transfers{};
    u64 transform_feedback_ends{};
    u64 draws{};
    u64 dispatches{};
    u64 barriers{};
    u64 pipeline_binds{};
    u64 push_constants{};
    u64 push_constant_repeats{};  ///< wrote the bytes the range already held
    u64 push_constants_skipped{}; ///< repeats left out (SetSkipPushConstants)
};

/// One call site of a transfer command: how often it recorded and how much it moved (bytes for
/// buffer destinations, texels for image destinations).
struct TransferSite {
    const char* file{};
    u32 line{};
    Transfer kind{};
    u64 count{};
    u64 amount{};
};

namespace Detail {
extern std::atomic<bool> active;
inline thread_local Counts counts;

void OnTransfer(Transfer kind, u64 amount, const std::source_location& location);
/// True when the push must not be recorded: a repeat, with skipping on.
[[nodiscard]] bool OnPushConstants(VkCommandBuffer cmdbuf, VkPipelineLayout layout,
                                   VkShaderStageFlags stages, u32 offset, u32 size,
                                   const void* values);
void OnBegin();
void OnBindPipeline(VkCommandBuffer cmdbuf);
} // namespace Detail

/// Turns the watch on, before the threads that record commands start using it.
/// trace_transfer_sites also keeps per call site transfer counts (TakeTransferSites).
void Activate(bool trace_transfer_sites);

/// While on (and the watch is active), vk::CommandBuffer leaves out a push constant write of the
/// bytes its range already holds in the command buffer.
void SetSkipPushConstants(bool skip);

[[nodiscard]] inline bool Active() noexcept {
    return Detail::active.load(std::memory_order_relaxed);
}

/// This thread's counters.
[[nodiscard]] inline const Counts& ThreadCounts() noexcept {
    return Detail::counts;
}

/// This thread's transfer call sites since the last call, the most frequent first.
[[nodiscard]] std::vector<TransferSite> TakeTransferSites();

[[nodiscard]] const char* TransferName(Transfer kind);

/// Whether a transfer command's destination is a buffer (its amount is in bytes).
[[nodiscard]] constexpr bool WritesBuffer(Transfer kind) {
    return kind == Transfer::CopyBuffer || kind == Transfer::CopyImageToBuffer ||
           kind == Transfer::FillBuffer || kind == Transfer::CopyQueryPoolResults;
}

} // namespace Vulkan::vk::CommandWatch
