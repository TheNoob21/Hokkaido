// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cstring>
#include <utility>

#include "video_core/vulkan_common/push_constant_cache.h"
#include "video_core/vulkan_common/vulkan_command_watch.h"

namespace Vulkan::vk::CommandWatch {

namespace Detail {
std::atomic<bool> active{false};
} // namespace Detail

namespace {
std::atomic<bool> g_trace_transfer_sites{false};
std::atomic<bool> g_skip_push_constants{false};
/// Command buffer begins on every thread: a command buffer can begin on one thread and be
/// recorded on another, so each thread's push constant cache checks this instead.
std::atomic<u64> g_begin_count{0};
thread_local PushConstantCache t_push_constants;
thread_local std::vector<TransferSite> t_transfer_sites;
} // Anonymous namespace

void Activate(bool trace_transfer_sites) {
    g_trace_transfer_sites.store(trace_transfer_sites, std::memory_order_relaxed);
    Detail::active.store(true, std::memory_order_relaxed);
}

void SetSkipPushConstants(bool skip) {
    g_skip_push_constants.store(skip, std::memory_order_relaxed);
}

void Detail::OnTransfer(Transfer kind, u64 amount, const std::source_location& location) {
    ++counts.transfers;
    if (!g_trace_transfer_sites.load(std::memory_order_relaxed)) {
        return;
    }
    const char* const file = location.file_name();
    const u32 line = location.line();
    for (TransferSite& site : t_transfer_sites) {
        if (site.line == line && site.kind == kind &&
            (site.file == file || std::strcmp(site.file, file) == 0)) {
            ++site.count;
            site.amount += amount;
            return;
        }
    }
    t_transfer_sites.push_back({file, line, kind, 1, amount});
}

bool Detail::OnPushConstants(VkCommandBuffer cmdbuf, VkPipelineLayout layout,
                             VkShaderStageFlags stages, u32 offset, u32 size, const void* values) {
    ++counts.push_constants;
    // A skipped push leaves the cache as it is: the range already holds these bytes.
    if (!t_push_constants.Push(g_begin_count.load(std::memory_order_relaxed), cmdbuf, layout,
                               stages, offset, size, values)) {
        return false;
    }
    ++counts.push_constant_repeats;
    if (!g_skip_push_constants.load(std::memory_order_relaxed)) {
        return false;
    }
    ++counts.push_constants_skipped;
    return true;
}

void Detail::OnBegin() {
    g_begin_count.fetch_add(1, std::memory_order_relaxed);
}

void Detail::OnBindPipeline(VkCommandBuffer cmdbuf) {
    ++counts.pipeline_binds;
    t_push_constants.BindPipeline(cmdbuf);
}

std::vector<TransferSite> TakeTransferSites() {
    std::vector<TransferSite> sites = std::exchange(t_transfer_sites, {});
    std::ranges::sort(sites, [](const TransferSite& lhs, const TransferSite& rhs) {
        return lhs.count > rhs.count;
    });
    return sites;
}

const char* TransferName(Transfer kind) {
    switch (kind) {
    case Transfer::CopyBuffer:
        return "copy_buffer";
    case Transfer::CopyBufferToImage:
        return "buffer_to_image";
    case Transfer::CopyImageToBuffer:
        return "image_to_buffer";
    case Transfer::CopyImage:
        return "copy_image";
    case Transfer::BlitImage:
        return "blit";
    case Transfer::ResolveImage:
        return "resolve";
    case Transfer::ClearColorImage:
        return "clear_color";
    case Transfer::FillBuffer:
        return "fill";
    case Transfer::CopyQueryPoolResults:
        return "query_results";
    case Transfer::Count:
        break;
    }
    return "?";
}

} // namespace Vulkan::vk::CommandWatch
