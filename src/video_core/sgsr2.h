// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <array>
#include <cstdint>

#include "common/settings.h"

// Snapdragon Game Super Resolution 2 as temporal anti-aliasing, offered as a window adapting
// filter. In a game with a motion and depth provider (the Vulkan renderer has one for Ocarina of
// Time) it replaces the game's anti-aliasing inside the frame, at the render resolution, and the
// window is scaled with SGSR1 EdgeDir (present.h). Other games get SGSR1 EdgeDir alone.
//
// With oot_sgsr2_upscale on and the resolution scaled below 1x, SGSR2 in Ocarina of Time writes
// the game's output at full size instead (FullSizeRefusal): the scene stays at the render
// resolution, the output and the image the game presents are kept at full size, and the presenter
// shows that image without scaling it again when it covers the screen (CoversScreen).
namespace VideoCommon::Sgsr2 {

/// SGSR2 is the selected window adapting filter.
inline bool Selected() {
    return Settings::values.scaling_filter.GetValue() == Settings::ScalingFilter::Sgsr2;
}

/// SGSR2 is selected and asked to write Ocarina of Time's output at full size.
inline bool UpscaleSelected() {
    return Selected() && Settings::values.oot_sgsr2_upscale.GetValue();
}

/// Where one of a frame's inputs came from.
struct Stamp {
    std::uint64_t frame{};
    const void* channel{};
    std::array<unsigned, 2> extent{};
    bool present{};
    /// The size SGSR2 writes and keeps its history at. Only a recorded frame's stamp has one;
    /// Association does not compare it.
    std::array<unsigned, 2> output{};
};

/// Why a frame's color, camera and depth can't be used together with its output, or null.
inline const char* Association(const Stamp& output, const Stamp& color, const Stamp& camera,
                               const Stamp& depth) {
    if (!color.present)
        return "no tonemapped color";
    if (!camera.present)
        return "no scene camera";
    if (!depth.present)
        return "no scene depth";
    for (const auto& sample : {color, camera, depth}) {
        if (sample.frame != output.frame)
            return "different frame";
        if (sample.channel != output.channel)
            return "different channel";
        if (sample.extent != output.extent || !sample.extent[0] || !sample.extent[1])
            return "different extent";
    }
    return nullptr;
}

enum class ResetReason : unsigned {
    None,
    FirstUse,
    Fallback,
    SettingChange,
    ExtentChange,
    ScaleChange,
    FrameDiscontinuity,
    ChannelChange,
    CameraDiscontinuity,
    CameraCut,
    InvalidCamera,
    VulkanFailure,
    Count
};

constexpr const char* ResetName(ResetReason reason) {
    switch (reason) {
    case ResetReason::None:
        return "none";
    case ResetReason::FirstUse:
        return "first-use";
    case ResetReason::Fallback:
        return "fallback";
    case ResetReason::SettingChange:
        return "setting-change";
    case ResetReason::ExtentChange:
        return "extent-change";
    case ResetReason::ScaleChange:
        return "scale-change";
    case ResetReason::FrameDiscontinuity:
        return "frame-discontinuity";
    case ResetReason::ChannelChange:
        return "channel-change";
    case ResetReason::CameraDiscontinuity:
        return "camera-discontinuity";
    case ResetReason::CameraCut:
        return "camera-cut";
    case ResetReason::InvalidCamera:
        return "invalid-camera";
    case ResetReason::VulkanFailure:
        return "vulkan-failure";
    default:
        return "unknown";
    }
}

/// SGSR2 writes 1x to 2x the render resolution on each axis: its upscale kernel is made for up to
/// twice the render resolution.
inline bool SupportedOutput(std::array<unsigned, 2> render, std::array<unsigned, 2> output) {
    for (unsigned axis = 0; axis < 2; ++axis) {
        if (output[axis] < render[axis] || output[axis] > render[axis] * 2)
            return false;
    }
    return true;
}

/// Why SGSR2, asked to, can't write the output at its full size from the scene at the render
/// resolution, or null when it can: the render resolution must be below the full size, SGSR2 must
/// be able to write the full size from it (SupportedOutput), and the full size must fit the screen
/// area of the window. A larger output (a docked one on a phone's screen) stays at the render
/// resolution.
inline const char* FullSizeRefusal(std::array<unsigned, 2> render, std::array<unsigned, 2> full,
                                   std::array<unsigned, 2> screen) {
    if (render == full)
        return "the render resolution is the full size";
    if (!SupportedOutput(render, full))
        return "the full size is not 1x to 2x the render resolution";
    if (full[0] > screen[0] || full[1] > screen[1])
        return "the full size is larger than the screen";
    return nullptr;
}

/// A full-size output is shown as it is, without the window adapting filter, when its crop is at
/// least the screen area of the window (a known one): no filter has anything left to upscale.
inline bool CoversScreen(std::array<unsigned, 2> crop, std::array<unsigned, 2> screen) {
    return screen[0] && screen[1] && crop[0] >= screen[0] && crop[1] >= screen[1];
}

/// Why the history can't continue into this frame, judged from where the frames came from: a
/// pending invalidation, the first frame, or a change of extent (render or output), scale,
/// channel or frame. Camera cuts are the motion provider's to judge.
inline ResetReason StreamResetReason(const Stamp& before, unsigned before_scale, const Stamp& now,
                                     unsigned scale, ResetReason invalidated) {
    if (!before.present)
        return ResetReason::FirstUse;
    if (invalidated != ResetReason::None)
        return invalidated;
    if (now.extent != before.extent || now.output != before.output)
        return ResetReason::ExtentChange;
    if (scale != before_scale)
        return ResetReason::ScaleChange;
    if (now.channel != before.channel)
        return ResetReason::ChannelChange;
    if (now.frame != before.frame + 1)
        return ResetReason::FrameDiscontinuity;
    return ResetReason::None;
}

/// After Limit Vulkan failures in a row without a successful record, SGSR2 stays off for the
/// session and the game keeps its own fallback.
struct FailureLatch {
    static constexpr unsigned Limit = 3;
    unsigned failures{};
    bool latched{};
    bool OnVulkanFailure() {
        if (latched)
            return false;
        failures = std::min(failures + 1, Limit);
        if (failures < Limit)
            return false;
        latched = true;
        return true;
    }
    void OnSuccess() {
        if (!latched)
            failures = 0;
    }
};

} // namespace VideoCommon::Sgsr2
