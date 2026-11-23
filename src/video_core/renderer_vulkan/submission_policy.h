// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <charconv>
#include <optional>
#include <string_view>

#include "common/common_types.h"

namespace Vulkan::SubmissionPolicy {

inline constexpr u32 DefaultNativeBudget = 128;
/// Draws between dispatches to the Vulkan worker on Android. It was 4: the worker slept nearly
/// every time, and its futex wake took about 8 % of the GPU back thread.
inline constexpr u32 DefaultAndroidDispatchDraws = 16;

enum class Action {
    None,
    Dispatch,
    Flush,
};

inline std::optional<u32> ParseBudget(std::string_view value) {
    if (value.empty()) {
        return std::nullopt;
    }
    u32 budget{};
    const auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), budget);
    if (error != std::errc{} || end != value.data() + value.size() || budget == 0) {
        return std::nullopt;
    }
    return budget;
}

/// Android checks every 4 draws: it flushes at the first check at or past 512 draws, and
/// dispatches at the checks before that which end a group of `android_dispatch_draws` (a power of
/// two, 4 or more; 4 dispatches at every check).
constexpr Action Advance(u32& counter, bool native, bool android,
                         u32 native_budget = DefaultNativeBudget, u32 legacy_budget = 4096,
                         u32 android_dispatch_draws = 4) {
    ++counter;
    if (native && !android) {
        if (counter >= native_budget) {
            counter = 0;
            return Action::Flush;
        }
        return counter % 32 == 0 ? Action::Dispatch : Action::None;
    }
    const u32 check_mask = android ? 3 : 31;
    if ((counter & check_mask) != check_mask) {
        return Action::None;
    }
    if (counter < (android ? 512U : legacy_budget)) {
        const u32 dispatch_mask = android_dispatch_draws - 1;
        if (android && (counter & dispatch_mask) != dispatch_mask) {
            return Action::None;
        }
        return Action::Dispatch;
    }
    counter = 0;
    return Action::Flush;
}

} // namespace Vulkan::SubmissionPolicy
