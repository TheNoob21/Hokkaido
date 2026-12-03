// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <array>
#include <cstdint>

#include <catch2/catch_test_macros.hpp>

#include "video_core/vulkan_common/push_constant_cache.h"

namespace {

using Vulkan::PushConstantCache;

template <typename Handle>
Handle FakeHandle(std::uintptr_t value) {
    return reinterpret_cast<Handle>(value);
}

const VkCommandBuffer CMDBUF_A = FakeHandle<VkCommandBuffer>(0x1000);
const VkCommandBuffer CMDBUF_B = FakeHandle<VkCommandBuffer>(0x2000);
const VkPipelineLayout LAYOUT_A = FakeHandle<VkPipelineLayout>(0x3000);
const VkPipelineLayout LAYOUT_B = FakeHandle<VkPipelineLayout>(0x4000);
constexpr VkShaderStageFlags VERTEX = VK_SHADER_STAGE_VERTEX_BIT;
constexpr VkShaderStageFlags FRAGMENT = VK_SHADER_STAGE_FRAGMENT_BIT;
constexpr VkShaderStageFlags GRAPHICS = VERTEX | FRAGMENT;

constexpr std::array<u32, 4> WORDS_1{1, 2, 3, 4};
constexpr std::array<u32, 4> WORDS_2{1, 2, 3, 5};

bool Push(PushConstantCache& cache, const std::array<u32, 4>& words, u64 begins = 1,
          VkCommandBuffer cmdbuf = CMDBUF_A, VkPipelineLayout layout = LAYOUT_A,
          VkShaderStageFlags stages = GRAPHICS, u32 offset = 0) {
    return cache.Push(begins, cmdbuf, layout, stages, offset, sizeof(words), words.data());
}

} // Anonymous namespace

TEST_CASE("PushConstantCache: a push of the bound bytes repeats", "[video_core][vulkan]") {
    PushConstantCache cache;
    REQUIRE_FALSE(Push(cache, WORDS_1));
    REQUIRE(Push(cache, WORDS_1));
    REQUIRE(Push(cache, WORDS_1));
}

TEST_CASE("PushConstantCache: other bytes are written, then repeat", "[video_core][vulkan]") {
    PushConstantCache cache;
    REQUIRE_FALSE(Push(cache, WORDS_1));
    REQUIRE_FALSE(Push(cache, WORDS_2));
    REQUIRE(Push(cache, WORDS_2));
    REQUIRE_FALSE(Push(cache, WORDS_1));
}

TEST_CASE("PushConstantCache: a pipeline bind forgets the bound bytes", "[video_core][vulkan]") {
    PushConstantCache cache;
    REQUIRE_FALSE(Push(cache, WORDS_1));
    cache.BindPipeline(CMDBUF_A);
    REQUIRE_FALSE(Push(cache, WORDS_1));
    REQUIRE(Push(cache, WORDS_1));
    // A bind on another command buffer leaves this one's values.
    cache.BindPipeline(CMDBUF_B);
    REQUIRE(Push(cache, WORDS_1));
}

TEST_CASE("PushConstantCache: a command buffer begin forgets the bound bytes",
          "[video_core][vulkan]") {
    PushConstantCache cache;
    REQUIRE_FALSE(Push(cache, WORDS_1, 1));
    REQUIRE_FALSE(Push(cache, WORDS_1, 2));
    REQUIRE(Push(cache, WORDS_1, 2));
}

TEST_CASE("PushConstantCache: another command buffer or layout starts over",
          "[video_core][vulkan]") {
    PushConstantCache cache;
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A));
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_B));
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A));
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_B));
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A));
    REQUIRE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A));
}

TEST_CASE("PushConstantCache: an overlapping push in a shared stage forgets the range",
          "[video_core][vulkan]") {
    PushConstantCache cache;
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, GRAPHICS, 0));
    // Bytes 8..23 of the vertex stage: overlaps bytes 8..15 of the first range.
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, VERTEX, 8));
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, GRAPHICS, 0));
    // The second range was forgotten by the third push too.
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, VERTEX, 8));
}

TEST_CASE("PushConstantCache: ranges of other stages or bytes stay known", "[video_core][vulkan]") {
    PushConstantCache cache;
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, VERTEX, 0));
    REQUIRE_FALSE(Push(cache, WORDS_2, 1, CMDBUF_A, LAYOUT_A, FRAGMENT, 0));
    REQUIRE_FALSE(Push(cache, WORDS_2, 1, CMDBUF_A, LAYOUT_A, VERTEX, 16));
    REQUIRE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, VERTEX, 0));
    REQUIRE(Push(cache, WORDS_2, 1, CMDBUF_A, LAYOUT_A, FRAGMENT, 0));
    REQUIRE(Push(cache, WORDS_2, 1, CMDBUF_A, LAYOUT_A, VERTEX, 16));
    REQUIRE(cache.NumRanges() == 3);
}

TEST_CASE("PushConstantCache: the same bytes with other stages are written",
          "[video_core][vulkan]") {
    PushConstantCache cache;
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, VERTEX, 0));
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, GRAPHICS, 0));
    REQUIRE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, GRAPHICS, 0));
    // The graphics push replaced the vertex-only range.
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, VERTEX, 0));
}

TEST_CASE("PushConstantCache: large pushes and a full cache are never skipped",
          "[video_core][vulkan]") {
    PushConstantCache cache;
    std::array<u8, PushConstantCache::MAX_BYTES + 4> large{};
    REQUIRE_FALSE(cache.Push(1, CMDBUF_A, LAYOUT_A, VERTEX, 0, sizeof(large), large.data()));
    REQUIRE_FALSE(cache.Push(1, CMDBUF_A, LAYOUT_A, VERTEX, 0, sizeof(large), large.data()));

    cache.Reset();
    for (u32 i = 0; i < PushConstantCache::MAX_RANGES; ++i) {
        REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, VERTEX, i * 16));
    }
    REQUIRE(cache.NumRanges() == PushConstantCache::MAX_RANGES);
    const u32 extra = PushConstantCache::MAX_RANGES * 16;
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, VERTEX, extra));
    REQUIRE_FALSE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, VERTEX, extra));
    REQUIRE(Push(cache, WORDS_1, 1, CMDBUF_A, LAYOUT_A, VERTEX, 0));
}
