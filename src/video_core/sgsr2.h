// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/settings.h"

// Snapdragon Game Super Resolution 2 as temporal anti-aliasing, offered as a window adapting
// filter. In a game with a motion and depth provider (the Vulkan renderer has one for Ocarina of
// Time) it replaces the game's anti-aliasing inside the frame, at the render resolution, and the
// window is scaled with SGSR1 EdgeDir (present.h). Other games get SGSR1 EdgeDir alone.
namespace VideoCommon::Sgsr2 {

/// SGSR2 is the selected window adapting filter.
inline bool Selected() {
    return Settings::values.scaling_filter.GetValue() == Settings::ScalingFilter::Sgsr2;
}

} // namespace VideoCommon::Sgsr2
