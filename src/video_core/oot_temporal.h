// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>

#include "video_core/sgsr2.h"

// Ocarina of Time's camera for SGSR2 (video_core/sgsr2.h): reprojection between its view
// projection matrices, and the camera cuts that drop the history.
namespace VideoCommon::OotTemporal {
using Matrix = std::array<float, 16>;

/// Reproject depth from the current clip space directly into the previous camera's clip space.
inline std::optional<Matrix> ClipToPreviousClip(const Matrix& current, const Matrix& previous) {
    std::array<std::array<double, 8>, 4> rows{};
    for (size_t i = 0; i < 4; ++i) {
        std::copy_n(current.begin() + i * 4, 4, rows[i].begin());
        rows[i][i + 4] = 1.0;
    }
    for (size_t col = 0; col < 4; ++col) {
        const auto pivot =
            std::max_element(rows.begin() + col, rows.end(), [col](const auto& a, const auto& b) {
                return std::abs(a[col]) < std::abs(b[col]);
            });
        std::swap(rows[col], *pivot);
        const double divisor = rows[col][col];
        if (!std::isfinite(divisor) || std::abs(divisor) < 1e-10) {
            return std::nullopt;
        }
        for (double& value : rows[col]) {
            value /= divisor;
        }
        for (size_t row = 0; row < 4; ++row) {
            if (row == col) {
                continue;
            }
            const double scale = rows[row][col];
            for (size_t i = 0; i < 8; ++i) {
                rows[row][i] -= scale * rows[col][i];
            }
        }
    }
    Matrix result{};
    for (size_t row = 0; row < 4; ++row) {
        for (size_t col = 0; col < 4; ++col) {
            double value{};
            for (size_t i = 0; i < 4; ++i) {
                value += previous[row * 4 + i] * rows[i][col + 4];
            }
            result[row * 4 + col] = static_cast<float>(value);
        }
    }
    if (!std::ranges::all_of(result, [](float value) { return std::isfinite(value); })) {
        return std::nullopt;
    }
    return result;
}

// Shared camera/Link pass writes previous UV minus current UV, in render pixels.
constexpr std::array<float, 2> SgsrMotion(std::array<float, 2> pixels,
                                          std::array<unsigned, 2> extent) {
    return {-2.0f * pixels[0] / extent[0], 2.0f * pixels[1] / extent[1]};
}

// Dimensionless clip anchors: center and four interior corners, at about 100 and 1000 near
// distances for a long-range GL projection. No world-unit/origin-dependent VP entry threshold.
// A majority at either depth moving at least half a viewport diagnoses a large camera jump.
inline std::optional<bool> ReprojectionChanged(const Matrix& from, const Matrix& to,
                                               bool continuity) {
    const auto transform = ClipToPreviousClip(from, to);
    if (!transform)
        return std::nullopt;
    constexpr std::array<std::array<float, 2>, 5> xy{
        {{0, 0}, {-0.5f, -0.5f}, {0.5f, -0.5f}, {-0.5f, 0.5f}, {0.5f, 0.5f}}};
    for (const float z : {0.98f, 0.998f}) {
        unsigned changed{}, invalid{};
        for (const auto point : xy) {
            const std::array<double, 4> clip{point[0], point[1], z, 1};
            std::array<double, 4> before{};
            for (size_t row = 0; row < 4; ++row)
                for (size_t col = 0; col < 4; ++col)
                    before[row] += (*transform)[row * 4 + col] * clip[col];
            double magnitude{};
            for (double value : before)
                magnitude = std::max(magnitude, std::abs(value));
            if (!std::isfinite(magnitude) || magnitude == 0 || before[3] <= magnitude * 1e-6) {
                if (continuity)
                    return true;
                ++invalid;
                continue;
            }
            const double x = before[0] / before[3], y = before[1] / before[3];
            const double displacement = 0.5 * std::hypot(x - point[0], y - point[1]);
            if (continuity) {
                if (displacement > 0.0005 || std::abs(before[2] / before[3] - z) > 0.0005)
                    return true;
            } else {
                changed += displacement >= 0.5;
            }
        }
        if (changed + invalid >= 3)
            return true;
    }
    return false;
}

/// Why the history can't continue into this frame as the camera sees it: invalid matrices, a
/// previous camera that does not continue the last recorded frame's current one (last), or a cut
/// between the previous and the current camera.
inline Sgsr2::ResetReason CameraResetReason(const Matrix& last, const Matrix& current,
                                            const Matrix& previous) {
    for (size_t i = 0; i < current.size(); ++i) {
        if (!std::isfinite(current[i]) || !std::isfinite(previous[i]))
            return Sgsr2::ResetReason::InvalidCamera;
    }
    if (previous != last) {
        const auto mismatch = ReprojectionChanged(previous, last, true);
        if (!mismatch)
            return Sgsr2::ResetReason::InvalidCamera;
        if (*mismatch)
            return Sgsr2::ResetReason::CameraDiscontinuity;
    }
    const auto cut = ReprojectionChanged(current, previous, false);
    if (!cut)
        return Sgsr2::ResetReason::InvalidCamera;
    return *cut ? Sgsr2::ResetReason::CameraCut : Sgsr2::ResetReason::None;
}

/// The last recorded frame, as far as the history is concerned.
struct History {
    Sgsr2::Stamp stamp{};
    unsigned scale{};
    Matrix camera{};
};

/// The rule the SGSR2 pass and this camera apply together: the pass's own reasons first
/// (Sgsr2::StreamResetReason), then the camera's.
inline Sgsr2::ResetReason HistoryResetReason(const History& before, const Sgsr2::Stamp& now,
                                             unsigned scale, const Matrix& current,
                                             const Matrix& previous,
                                             Sgsr2::ResetReason invalidated) {
    const auto stream =
        Sgsr2::StreamResetReason(before.stamp, before.scale, now, scale, invalidated);
    if (stream != Sgsr2::ResetReason::None)
        return stream;
    return CameraResetReason(before.camera, current, previous);
}

inline bool ResetHistory(const History& before, const Sgsr2::Stamp& now, unsigned scale,
                         const Matrix& current, const Matrix& previous, bool invalidated) {
    return HistoryResetReason(before, now, scale, current, previous,
                              invalidated ? Sgsr2::ResetReason::Fallback
                                          : Sgsr2::ResetReason::None) != Sgsr2::ResetReason::None;
}
} // namespace VideoCommon::OotTemporal
