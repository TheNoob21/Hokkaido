// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <chrono>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>

#include "common/logging.h"

namespace Vulkan {

/// A renderer switch from the environment, off by default. NAME=1 turns it on for the session;
/// NAME_FILE=<path> turns it on while that file exists, checked at most once a second, to compare
/// both states in one run. Changes are logged.
class RuntimeSwitch {
public:
    explicit RuntimeSwitch(const char* name_) : name{name_} {
        const char* const value = std::getenv(name);
        always = value != nullptr && std::strcmp(value, "1") == 0;
        if (const char* const file = std::getenv((std::string{name} + "_FILE").c_str())) {
            path = file;
        }
        if (always) {
            LOG_INFO(Render_Vulkan, "{}: on", name);
        } else if (!path.empty()) {
            LOG_INFO(Render_Vulkan, "{}: on while {} exists", name, path);
        }
    }

    /// Whether the switch can turn on in this session.
    [[nodiscard]] bool Requested() const noexcept {
        return always || !path.empty();
    }

    /// One thread only.
    [[nodiscard]] bool On() {
        if (always || path.empty()) {
            return always;
        }
        const auto now = std::chrono::steady_clock::now();
        if (now < next_check) {
            return state;
        }
        next_check = now + std::chrono::seconds{1};
        std::error_code error;
        const bool exists = std::filesystem::exists(path, error);
        if (exists != state) {
            state = exists;
            LOG_INFO(Render_Vulkan, "{}: {}", name, state ? "on" : "off");
        }
        return state;
    }

private:
    const char* name;
    std::string path;
    bool always{};
    bool state{};
    std::chrono::steady_clock::time_point next_check{};
};

} // namespace Vulkan
