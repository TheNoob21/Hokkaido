// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <functional>
#include <random>
#include <set>
#include <utility>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "core/gpu_dirty_memory_manager.h"

TEST_CASE("GPUDirtyMemoryManager reports collected writes until they are gathered",
          "[core][gpu_dirty_memory]") {
    Core::GPUDirtyMemoryManager manager;
    manager.Collect(0x10040, 0x10);
    manager.Collect(0x20000, 0x40);

    REQUIRE(manager.Overlaps(0x10040, 1));
    REQUIRE(manager.Overlaps(0x10000, 0x1000));
    REQUIRE(manager.Overlaps(0x20000, 4));
    REQUIRE_FALSE(manager.Overlaps(0x10000, 0x40));
    REQUIRE_FALSE(manager.Overlaps(0x10080, 0x40));
    REQUIRE_FALSE(manager.Overlaps(0x30000, 0x1000));

    std::vector<std::pair<PAddr, size_t>> gathered;
    std::function<void(PAddr, size_t)> callback = [&](PAddr address, size_t size) {
        gathered.emplace_back(address, size);
    };
    manager.Gather(callback);

    REQUIRE(gathered.size() == 2);
    REQUIRE_FALSE(manager.Overlaps(0x10000, 0x1000));
    REQUIRE_FALSE(manager.Overlaps(0x20000, 4));
}

TEST_CASE("GPUDirtyMemoryManager keeps every block of a write that crosses pages",
          "[core][gpu_dirty_memory]") {
    Core::GPUDirtyMemoryManager manager;
    std::set<u64> actual;
    std::function<void(PAddr, size_t)> callback = [&](PAddr address, size_t size) {
        for (u64 block = address >> 6; block <= (address + size - 1) >> 6; ++block) {
            actual.insert(block);
        }
    };
    const auto check = [&](u64 offset, u64 size) {
        actual.clear();
        manager.Collect(0x7000, 0x40);
        manager.Collect(0x10000 + offset, size);
        manager.Gather(callback);
        std::set<u64> expected{0x7000 >> 6};
        for (u64 block = (0x10000 + offset) >> 6; block <= (0x10000 + offset + size - 1) >> 6;
             ++block) {
            expected.insert(block);
        }
        REQUIRE(actual == expected);
        actual.clear();
        manager.Gather(callback);
        REQUIRE(actual.empty());
    };
    for (const auto& [offset, size] :
         {std::pair<u64, u64>{600, 1960}, {0, 4096}, {1000, 3000}, {2047, 2}, {64, 2048}}) {
        check(offset, size);
    }
    std::mt19937 random{0x1591};
    for (size_t i = 0; i < 1000; ++i) {
        check(random() % 2048, 1 + random() % 8192);
    }
    manager.Collect(0x10000, 0);
    manager.Gather(callback);
    REQUIRE(actual.empty());
}
