// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>

/// Emulated mesh draws (no VK_EXT_mesh_shader): each runs compute dispatches, its expansion,
/// outside the render pass, then draws their output inside it, so each ends the open pass.
namespace Vulkan::MeshBatch {

/// Counters for the frame trace, totals since they were last taken.
struct Stats {
    std::uint64_t draws{};       ///< emulated draws recorded
    std::uint64_t dispatches{};  ///< expansion dispatches recorded
    std::uint64_t pass_breaks{}; ///< open render passes ended by an emulated draw
    /// Runs: emulated draws that follow each other with no other render pass end between them,
    /// counted when the next emulated draw does not follow.
    std::uint64_t runs{};
    std::uint64_t run_draws{};
    std::uint64_t run_max{};
    std::array<std::uint64_t, 5> run_lengths{}; ///< runs of 1, 2, 3-4, 5-8 and 9 or more draws
};

/// Index of a run of `length` draws in Stats::run_lengths.
constexpr std::size_t RunLengthBucket(std::uint64_t length) {
    return length <= 1 ? 0 : length == 2 ? 1 : length <= 4 ? 2 : length <= 8 ? 3 : 4;
}

/// Follows runs of emulated draws by render pass serial (changed by every pass begin and end).
class RunTracker {
public:
    /// An emulated draw, before it can end the pass. Returns the length of its run so far.
    std::uint64_t OnDraw(bool pass_open, std::uint64_t pass_serial, Stats& stats) {
        if (has_last && pass_open && pass_serial == last_serial) {
            return ++length;
        }
        Close(stats);
        length = 1;
        return length;
    }

    /// The draw requested its render pass: the serial of the pass it draws in.
    void OnDrawPass(std::uint64_t pass_serial) {
        last_serial = pass_serial;
        has_last = true;
    }

    /// Length of the run before the current one (0 before the first).
    [[nodiscard]] std::uint64_t LastClosed() const {
        return last_closed;
    }

private:
    void Close(Stats& stats) {
        if (length == 0) {
            return;
        }
        ++stats.runs;
        stats.run_draws += length;
        stats.run_max = (std::max)(stats.run_max, length);
        ++stats.run_lengths[RunLengthBucket(length)];
        last_closed = length;
        length = 0;
    }

    std::uint64_t last_serial{};
    bool has_last{};
    std::uint64_t length{};
    std::uint64_t last_closed{};
};

} // namespace Vulkan::MeshBatch
