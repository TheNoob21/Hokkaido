// SPDX-FileCopyrightText: Copyright 2020 yuzu Emulator Project
// SPDX-License-Identifier: GPL-2.0-or-later

#pragma once

#include <optional>

#include "common/common_types.h"

namespace Common {

struct MemoryInfo {
    u64 TotalPhysicalMemory{};
    u64 TotalSwapMemory{};
};

/**
 * Gets the memory info of the host system
 * @return Reference to a MemoryInfo struct with the physical and swap memory sizes in bytes
 */
[[nodiscard]] const MemoryInfo& GetMemInfo();

/**
 * Gets the memory the host can still give out without swapping (MemAvailable on Linux and
 * Android). Reads /proc/meminfo on each call: not for every frame.
 * @return The available memory in bytes, or std::nullopt where it is not known
 */
[[nodiscard]] std::optional<u64> GetAvailableMemory();

} // namespace Common
