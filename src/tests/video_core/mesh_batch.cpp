// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include <cstdint>
#include <catch2/catch_test_macros.hpp>
#include "video_core/renderer_vulkan/mesh_batch.h"
using namespace Vulkan::MeshBatch;

namespace {
/// A render pass serial as the scheduler keeps it: changed by every begin and end.
struct Passes {
    std::uint64_t serial{};
    bool open{};
    void End() {
        if (open) {
            ++serial;
            open = false;
        }
    }
    void Begin() {
        ++serial;
        open = true;
    }
};

/// An emulated draw recorded as without batching: it ends the open pass and begins another.
std::uint64_t UnbatchedDraw(RunTracker& runs, Passes& passes, Stats& stats) {
    const std::uint64_t length{runs.OnDraw(passes.open, passes.serial, stats)};
    passes.End();
    passes.Begin();
    runs.OnDrawPass(passes.serial);
    return length;
}
} // Anonymous namespace

TEST_CASE("Mesh runs follow emulated draws until another pass end", "[video_core][mesh_batch]") {
    RunTracker runs;
    Stats stats;
    Passes passes;
    passes.Begin();
    REQUIRE(UnbatchedDraw(runs, passes, stats) == 1);
    REQUIRE(UnbatchedDraw(runs, passes, stats) == 2);
    REQUIRE(UnbatchedDraw(runs, passes, stats) == 3);
    REQUIRE(stats.runs == 0); // the run is still open
    passes.End();             // a dispatch or copy between them
    passes.Begin();
    REQUIRE(UnbatchedDraw(runs, passes, stats) == 1);
    REQUIRE(stats.runs == 1);
    REQUIRE(stats.run_draws == 3);
    REQUIRE(stats.run_max == 3);
    REQUIRE(stats.run_lengths[RunLengthBucket(3)] == 1);
    REQUIRE(runs.LastClosed() == 3);
    // No pass open at the next draw (ended by a dispatch, none begun since).
    passes.End();
    REQUIRE(UnbatchedDraw(runs, passes, stats) == 1);
    REQUIRE(stats.runs == 2);
    REQUIRE(stats.run_draws == 4);
    REQUIRE(stats.run_lengths[RunLengthBucket(1)] == 1);
    REQUIRE(runs.LastClosed() == 1);
}

TEST_CASE("Mesh runs continue over draws that keep the pass open", "[video_core][mesh_batch]") {
    RunTracker runs;
    Stats stats;
    Passes passes;
    passes.Begin();
    REQUIRE(runs.OnDraw(passes.open, passes.serial, stats) == 1);
    runs.OnDrawPass(passes.serial); // batched: the pass stays open
    // Ordinary draws in between change nothing.
    REQUIRE(runs.OnDraw(passes.open, passes.serial, stats) == 2);
    runs.OnDrawPass(passes.serial);
    REQUIRE(runs.OnDraw(passes.open, passes.serial, stats) == 3);
    REQUIRE(stats.runs == 0);
}

TEST_CASE("Mesh run lengths fall in their buckets", "[video_core][mesh_batch]") {
    STATIC_REQUIRE(RunLengthBucket(0) == 0);
    STATIC_REQUIRE(RunLengthBucket(1) == 0);
    STATIC_REQUIRE(RunLengthBucket(2) == 1);
    STATIC_REQUIRE(RunLengthBucket(3) == 2);
    STATIC_REQUIRE(RunLengthBucket(4) == 2);
    STATIC_REQUIRE(RunLengthBucket(5) == 3);
    STATIC_REQUIRE(RunLengthBucket(8) == 3);
    STATIC_REQUIRE(RunLengthBucket(9) == 4);
    STATIC_REQUIRE(RunLengthBucket(1000) == 4);
}
