// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <catch2/catch_test_macros.hpp>

#include "video_core/renderer_vulkan/dispatch_barrier.h"

using Vulkan::DispatchBarrierCounts;
using Vulkan::DispatchBarrierTracker;

TEST_CASE("DispatchBarrierTracker: nothing pending at first", "[video_core][vulkan]") {
    const DispatchBarrierTracker tracker;
    const auto pending = tracker.Pending({});
    REQUIRE_FALSE(pending.attachments);
    REQUIRE_FALSE(pending.transfers);
    REQUIRE_FALSE(pending.transform_feedback);
}

TEST_CASE("DispatchBarrierTracker: writes stay pending until a barrier covers them",
          "[video_core][vulkan]") {
    DispatchBarrierTracker tracker;
    DispatchBarrierCounts counts{};
    ++counts.transfers;
    ++counts.transform_feedback_ends;
    REQUIRE(tracker.Pending(counts).transfers);
    REQUIRE(tracker.Pending(counts).transform_feedback);
    REQUIRE_FALSE(tracker.Pending(counts).attachments);
    tracker.Cover(counts);
    REQUIRE_FALSE(tracker.Pending(counts).transfers);
    REQUIRE_FALSE(tracker.Pending(counts).transform_feedback);
    ++counts.transfers;
    REQUIRE(tracker.Pending(counts).transfers);
}

TEST_CASE("DispatchBarrierTracker: the scheduler's pass end covers its own pass",
          "[video_core][vulkan]") {
    DispatchBarrierTracker tracker;
    DispatchBarrierCounts counts{};
    REQUIRE(tracker.PassEndsCovered(counts.render_pass_ends));
    ++counts.render_pass_ends;
    tracker.CoverPassEnds(counts.render_pass_ends);
    REQUIRE_FALSE(tracker.Pending(counts).attachments);
}

TEST_CASE("DispatchBarrierTracker: another pass end before it stays pending",
          "[video_core][vulkan]") {
    DispatchBarrierTracker tracker;
    DispatchBarrierCounts counts{};
    // A pass ended outside the scheduler (a blit, say), with no barrier of its own.
    ++counts.render_pass_ends;
    REQUIRE(tracker.Pending(counts).attachments);
    // The scheduler's next pass end does not cover it.
    REQUIRE_FALSE(tracker.PassEndsCovered(counts.render_pass_ends));
    ++counts.render_pass_ends;
    REQUIRE(tracker.Pending(counts).attachments);
    // A dispatch barrier that includes attachment writes does.
    tracker.Cover(counts);
    REQUIRE_FALSE(tracker.Pending(counts).attachments);
    REQUIRE(tracker.PassEndsCovered(counts.render_pass_ends));
}

TEST_CASE("NarrowDispatchBarrier: the full barrier's stages, shader writes only",
          "[video_core][vulkan]") {
    const auto masks = Vulkan::NarrowDispatchBarrier({}, true);
    REQUIRE(masks.src_stages == Vulkan::FULL_DISPATCH_BARRIER.src_stages);
    REQUIRE(masks.dst_stages == Vulkan::FULL_DISPATCH_BARRIER.dst_stages);
    REQUIRE(masks.src_access == VK_ACCESS_SHADER_WRITE_BIT);
    REQUIRE(masks.dst_access == VK_ACCESS_MEMORY_READ_BIT);
}

TEST_CASE("NarrowDispatchBarrier: pending writes are named", "[video_core][vulkan]") {
    const auto transfers = Vulkan::NarrowDispatchBarrier({.transfers = true}, true);
    REQUIRE(transfers.src_access == (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFER_WRITE_BIT));

    const auto attachments = Vulkan::NarrowDispatchBarrier({.attachments = true}, true);
    REQUIRE(attachments.src_access ==
            (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT |
             VK_ACCESS_DEPTH_STENCIL_ATTACHMENT_WRITE_BIT));

    const auto feedback = Vulkan::NarrowDispatchBarrier({.transform_feedback = true}, true);
    REQUIRE(feedback.src_access ==
            (VK_ACCESS_SHADER_WRITE_BIT | VK_ACCESS_TRANSFORM_FEEDBACK_WRITE_BIT_EXT |
             VK_ACCESS_TRANSFORM_FEEDBACK_COUNTER_WRITE_BIT_EXT));

    // Transform feedback writes without the extension: every write, as the full barrier.
    const auto unknown = Vulkan::NarrowDispatchBarrier({.transform_feedback = true}, false);
    REQUIRE(unknown.src_access == VK_ACCESS_MEMORY_WRITE_BIT);
}
