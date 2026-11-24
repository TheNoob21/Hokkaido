// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include <array>
#include <cstddef>
#include <limits>
#include <vector>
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

namespace {
// Models the decisions of StagingBufferPool::GetStagingBuffer for buffers of one size: reuse of an
// idle buffer, the cap's finish and re-tick, the erase of idle buffers and the creation of a new
// one. Sizes are counted in buffers. It uses the same helpers as the pool.
struct CapModel {
    struct Entry {
        int id;
        std::uint64_t tick;
        bool held;
    };
    std::vector<Entry> entries;
    std::uint64_t current = 1;
    std::uint64_t gpu = 0;
    std::uint64_t cap_finish_tick = 0;
    std::size_t cap = 4;
    std::size_t ceiling = 8;
    int finishes = 0;
    int next_id = 0;

    // A submission outside the cap (draw budget, fence, present); the GPU has not caught up.
    void Submit() {
        ++current;
    }
    bool Free(const Entry& e) const {
        return CanRecycle(false, e.held, gpu >= e.tick);
    }
    Entry* Find(int id) {
        for (Entry& e : entries)
            if (e.id == id)
                return &e;
        return nullptr;
    }
    std::optional<int> Reuse() {
        for (Entry& e : entries) {
            if (Free(e)) {
                e.tick = current;
                return e.id;
            }
        }
        return std::nullopt;
    }
    int Request() {
        if (const auto id = Reuse())
            return *id;
        const std::size_t pooled = entries.size() + 1;
        if (pooled > cap) {
            if (CapShouldFinish(current, cap_finish_tick, pooled, ceiling)) {
                const std::uint64_t submitted = current;
                Submit();
                gpu = submitted;
                ++finishes;
                for (Entry& e : entries)
                    RetickAfterFinish(e.tick, false, submitted, current);
                cap_finish_tick = current;
            }
            if (const auto id = Reuse())
                return *id;
            std::erase_if(entries, [this](const Entry& e) { return Free(e); });
        }
        entries.push_back({next_id, current, false});
        return next_id++;
    }
};
} // namespace

TEST_CASE("Buffers in use across several over-cap requests are never handed out again",
          "[video_core][mesh_lifetime]") {
    // Three bindings repacked in one bind call, each through an over-cap request, recorded after
    // the last one, with no other submission in between.
    CapModel pool;
    for (int i = 0; i < 4; ++i)
        pool.Request(); // in use by work being recorded in tick 1
    const int first = pool.Request();  // finish: the four are moved to tick 2, a new one made
    const int second = pool.Request(); // nothing submitted since: no finish
    const int third = pool.Request();
    REQUIRE(pool.finishes == 1);
    REQUIRE(first != second);
    REQUIRE(second != third);
    REQUIRE(first != third);
    for (const int id : {first, second, third}) {
        REQUIRE(pool.Find(id) != nullptr);
        REQUIRE_FALSE(pool.Free(*pool.Find(id)));
    }

    // Past the ceiling every over-cap request finishes again (it can free stream buffer
    // regions), and every finish moves the buffers of the recording, so they stay protected.
    const int fourth = pool.Request(); // 8 buffers: still at the ceiling, no finish
    REQUIRE(pool.finishes == 1);
    const int fifth = pool.Request();
    REQUIRE(pool.finishes == 2);
    const int sixth = pool.Request();
    REQUIRE(pool.finishes == 3);
    REQUIRE(pool.entries.size() == 10);
    for (const int id : {first, second, third, fourth, fifth, sixth}) {
        REQUIRE(pool.Find(id) != nullptr);
        REQUIRE_FALSE(pool.Free(*pool.Find(id)));
    }
}

TEST_CASE("A held buffer survives other submissions and cap finishes until released",
          "[video_core][mesh_lifetime]") {
    CapModel pool;
    for (int i = 0; i < 4; ++i)
        pool.Request();
    const int held = pool.entries.front().id;
    pool.Find(held)->held = true;
    pool.Submit(); // a submission outside the cap, completed by the GPU
    pool.gpu = pool.current - 1;
    REQUIRE_FALSE(pool.Free(*pool.Find(held)));
    for (int i = 0; i < 8; ++i)
        REQUIRE(pool.Request() != held);
    REQUIRE(pool.finishes >= 2);
    REQUIRE(pool.Find(held) != nullptr);

    // Released: stamped with the recording tick, free once that is submitted and done.
    CapModel::Entry& entry = *pool.Find(held);
    entry.held = false;
    TouchTick(entry.tick, false, pool.current);
    REQUIRE_FALSE(pool.Free(entry));
    pool.Submit();
    pool.gpu = pool.current - 1;
    REQUIRE(pool.Free(*pool.Find(held)));
}

TEST_CASE("A burst of over-cap requests waits for the GPU once per submission",
          "[video_core][mesh_lifetime]") {
    CapModel pool;
    for (int i = 0; i < 8; ++i)
        pool.Request();
    REQUIRE(pool.finishes == 1); // the fifth request; the next three stay under the ceiling
    pool.Submit();
    const int reused = pool.Request(); // finish: the buffers moved last time are now free
    REQUIRE(pool.finishes == 2);
    REQUIRE(reused < 8);
    REQUIRE(pool.entries.size() == 8);
    REQUIRE(CapShouldFinish(5, 4, 1, 8));
    REQUIRE_FALSE(CapShouldFinish(4, 4, 8, 8));
    REQUIRE(CapShouldFinish(4, 4, 9, 8));
}
