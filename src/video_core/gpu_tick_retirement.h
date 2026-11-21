// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace VideoCommon {
/// Own retired objects until the GPU has completed their last recorded use.
template <class T>
class GpuTickRetirement {
public:
    void Retire(std::uint64_t tick, T object) {
        entries.push_back({tick, std::move(object)});
    }
    template <class IsFree>
    void Collect(IsFree is_free) {
        std::erase_if(entries, [&](const Entry& entry) { return is_free(entry.tick); });
    }

private:
    struct Entry {
        std::uint64_t tick;
        T object;
    };
    std::vector<Entry> entries;
};
} // namespace VideoCommon
