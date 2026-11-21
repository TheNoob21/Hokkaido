// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include <array>
#include <limits>
#include <catch2/catch_test_macros.hpp>
#include "video_core/renderer_vulkan/mesh_buffer_lifetime.h"
using namespace Vulkan::MeshBufferLifetime;

TEST_CASE("Mesh staging cap protects held entries across all caches",
          "[video_core][mesh_lifetime]") {
    struct Entry {
        std::uint64_t tick;
        bool deferred;
    };
    std::array<std::array<Entry, 3>, 3> caches{};
    for (auto& cache : caches)
        cache = {{{5, false}, {4, false}, {std::numeric_limits<std::uint64_t>::max(), true}}};
    for (auto& cache : caches) {
        for (auto& e : cache)
            RetickAfterFinish(e.tick, e.deferred, 5, 6);
        REQUIRE(cache[0].tick == 6); // GPU tick 5 cannot recycle or erase the held ref.
        REQUIRE(cache[1].tick == 4); // Older completed allocations remain reusable.
        REQUIRE(cache[2].tick == std::numeric_limits<std::uint64_t>::max());
        REQUIRE(TouchTick(cache[0].tick, false, 7)); // Configure submitted tick 6.
        REQUIRE(cache[0].tick == 7);
        REQUIRE_FALSE(TouchTick(cache[0].tick, false, 7));
        REQUIRE(TouchTick(cache[0].tick, false, 8)); // Draw recording submitted again.
        REQUIRE(cache[0].tick == 8);
    }
}

TEST_CASE("Mesh Touch never shortens or releases deferred lifetimes",
          "[video_core][mesh_lifetime]") {
    std::uint64_t tick = 20;
    REQUIRE_FALSE(TouchTick(tick, false, 19));
    REQUIRE(tick == 20);
    REQUIRE_FALSE(TouchTick(tick, true, 21));
    REQUIRE(tick == 20);
    REQUIRE_FALSE(RetickAfterFinish(tick, false, 21, 22));
    REQUIRE(tick == 20);
    REQUIRE_FALSE(RetickAfterFinish(tick, true, 20, 22));
    REQUIRE(tick == 20);
}

TEST_CASE("Combined mesh task ranges are aligned disjoint and bounded",
          "[video_core][mesh_lifetime]") {
    for (const unsigned alignment : {4, 256, 512, 4096}) {
        for (const unsigned groups : {0, 1, 3, 357, 65535}) {
            const auto layout = MakeTaskLayout(groups, 800, alignment, 40, std::uint64_t{1} << 30);
            REQUIRE(layout.has_value());
            const auto effective = std::max(alignment, 256U);
            REQUIRE(layout->offsets_start % effective == 0);
            REQUIRE(layout->args_start % effective == 0);
            REQUIRE(layout->payload_bytes <= layout->offsets_start);
            REQUIRE(layout->offsets_start + layout->offsets_bytes <= layout->args_start);
            REQUIRE(layout->args_start + 40 == layout->total);
            REQUIRE(layout->payload_bytes >= 16);
            REQUIRE(layout->offsets_bytes >= 16);
        }
    }
    REQUIRE_FALSE(MakeTaskLayout(1, 1, 300, 40, 1024));
    REQUIRE_FALSE(MakeTaskLayout(1, 0, 256, 40, 1024));
    REQUIRE_FALSE(MakeTaskLayout(357, 800, 256, 40, 1024));
    REQUIRE_FALSE(MakeTaskLayout(~0U, ~0U, 256, 40, std::numeric_limits<std::uint64_t>::max()));
}

TEST_CASE("A held mesh ref survives a non-pool submit before later Configure requests",
          "[video_core][mesh_lifetime]") {
    std::uint64_t tick = 4;
    const bool held = true;
    // Texture work finished A=4, then repack requests staging in B=5. A late Touch has not run.
    REQUIRE_FALSE(CanRecycle(false, held, tick <= 4));
    REQUIRE_FALSE(RetickAfterFinish(tick, false, 5, 6)); // cap B cannot identify the older ref
    REQUIRE_FALSE(CanRecycle(false, held, tick <= 5)); // scoped hold prevents both reuse and erase
    REQUIRE(TouchTick(tick, false, 6)); // record/release into the actual consuming submission
    REQUIRE_FALSE(CanRecycle(false, false, tick <= 5));
    REQUIRE(CanRecycle(false, false, tick <= 6));
    REQUIRE_FALSE(CanRecycle(true, false, true));
}
