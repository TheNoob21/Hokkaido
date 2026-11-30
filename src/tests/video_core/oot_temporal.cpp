// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later
#include <limits>
#include <memory>
#include <string_view>
#include <catch2/catch_test_macros.hpp>
#include "video_core/delayed_destruction_ring.h"
#include "video_core/gpu_tick_retirement.h"
#include "video_core/oot_temporal.h"
#include "video_core/sgsr2.h"
using namespace VideoCommon::OotTemporal;
using namespace VideoCommon::Sgsr2;

TEST_CASE("OoT SGSR2 clip motion reconstructs previous UV", "[video_core][oot_temporal]") {
    for (const auto extent : {std::array<unsigned, 2>{640, 360}, {1280, 720}, {853, 479}}) {
        for (const auto pixels : {std::array<float, 2>{0, 0}, {8, -4}, {-12, 6}}) {
            const auto motion = SgsrMotion(pixels, extent);
            CHECK(std::abs(-0.5f * motion[0] - pixels[0] / extent[0]) < 1e-7f);
            CHECK(std::abs(0.5f * motion[1] - pixels[1] / extent[1]) < 1e-7f);
        }
    }
}

TEST_CASE("OoT temporal association rejects stale cross-channel or differently sized inputs",
          "[video_core][oot_temporal]") {
    int channel{}, other_channel{};
    const Stamp output{42, &channel, {1280, 720}, true};
    CHECK(Association(output, output, output, output) == nullptr);
    for (unsigned input = 0; input < 3; ++input) {
        for (unsigned fault = 0; fault < 4; ++fault) {
            std::array samples{output, output, output};
            auto& sample = samples[input];
            if (fault == 0)
                sample.present = false;
            if (fault == 1)
                --sample.frame;
            if (fault == 2)
                sample.channel = &other_channel;
            if (fault == 3)
                sample.extent = {640, 360};
            CHECK(Association(output, samples[0], samples[1], samples[2]) != nullptr);
        }
    }
}

TEST_CASE("OoT temporal history resets across fallback resize scale discontinuity and cuts",
          "[video_core][oot_temporal]") {
    int channel{}, other_channel{};
    Matrix identity{};
    for (unsigned i = 0; i < 4; ++i)
        identity[i * 5] = 1;
    const History before{{41, &channel, {640, 360}, true}, 1, identity};
    const Stamp now{42, &channel, {640, 360}, true};
    CHECK_FALSE(ResetHistory(before, now, 1, identity, identity, false));
    CHECK(ResetHistory(before, now, 1, identity, identity, true));
    CHECK(ResetHistory({}, now, 1, identity, identity, false));
    CHECK(ResetHistory(before, now, 2, identity, identity, false));
    for (unsigned fault = 0; fault < 3; ++fault) {
        auto changed = now;
        if (fault == 0)
            ++changed.frame;
        if (fault == 1)
            changed.channel = &other_channel;
        if (fault == 2)
            changed.extent = {1280, 720};
        CHECK(ResetHistory(before, changed, 1, identity, identity, false));
    }
    auto cut = identity;
    cut[3] = 1;
    CHECK(ResetHistory(before, now, 1, cut, identity, false));
    CHECK(ResetHistory(before, now, 1, cut, cut, false));
    auto discontinuous = identity;
    discontinuous[3] = 0.01f;
    CHECK(ResetHistory(before, now, 1, identity, discontinuous, false));
}

TEST_CASE("OoT camera reprojection rejects singular matrices", "[video_core][oot_temporal]") {
    Matrix current{}, previous{};
    CHECK_FALSE(ClipToPreviousClip(current, previous).has_value());
    for (unsigned i = 0; i < 4; ++i)
        current[i * 5] = previous[i * 5] = 1;
    previous[3] = 0.25f;
    const auto transform = ClipToPreviousClip(current, previous);
    REQUIRE(transform.has_value());
    CHECK(*transform == previous);
}

namespace {
Matrix Multiply(const Matrix& a, const Matrix& b) {
    Matrix result{};
    for (unsigned row = 0; row < 4; ++row)
        for (unsigned col = 0; col < 4; ++col)
            for (unsigned i = 0; i < 4; ++i)
                result[row * 4 + col] += a[row * 4 + i] * b[i * 4 + col];
    return result;
}
Matrix Camera(float yaw, float forward_move, float units, float origin) {
    const float near = 0.1f * units, far = 1000.0f * units;
    Matrix projection{1.2f,
                      0,
                      0,
                      0,
                      0,
                      1.8f,
                      0,
                      0,
                      0,
                      0,
                      -(far + near) / (far - near),
                      -2 * far * near / (far - near),
                      0,
                      0,
                      -1,
                      0};
    const float c = std::cos(yaw), t = std::sin(yaw);
    const float x = origin * units, z = (origin + forward_move) * units;
    Matrix view{c, 0, -t, -c * x + t * z, 0, 1, 0, 0, t, 0, c, -t * x - c * z, 0, 0, 0, 1};
    return Multiply(projection, view);
}
} // namespace

TEST_CASE("SGSR2 camera motion is independent of world units and origin",
          "[video_core][oot_temporal]") {
    int channel{};
    const Stamp now{42, &channel, {640, 360}, true};
    for (float units : {0.01f, 1.0f, 100.0f}) {
        for (float origin : {0.0f, 10000.0f}) {
            const auto previous = Camera(0, 0, units, origin);
            const auto current = Camera(0.02f, 0.1f, units, origin);
            const History before{{41, &channel, {640, 360}, true}, 1, previous};
            CHECK(HistoryResetReason(before, now, 1, current, previous, ResetReason::None) ==
                  ResetReason::None);
            const auto cut = Camera(2.0f, 0.1f, units, origin);
            CHECK(HistoryResetReason(before, now, 1, cut, previous, ResetReason::None) ==
                  ResetReason::CameraCut);
        }
    }
}

TEST_CASE("SGSR2 reprojection tolerates positive homogeneous camera scaling",
          "[video_core][oot_temporal]") {
    int channel{};
    const Stamp now{42, &channel, {640, 360}, true};
    const auto original_previous = Camera(0, 0, 1, 500);
    const History before{{41, &channel, {640, 360}, true}, 1, original_previous};
    for (float factor : {0.001f, 1.0f, 1000.0f}) {
        auto previous = original_previous, current = Camera(0.01f, 0.1f, 1, 500);
        for (auto& value : previous)
            value *= factor;
        for (auto& value : current)
            value *= factor;
        CHECK(HistoryResetReason(before, now, 1, current, previous, ResetReason::None) ==
              ResetReason::None);
    }
}

TEST_CASE("SGSR2 history reset decisions report the actual cause", "[video_core][oot_temporal]") {
    int channel{}, other{};
    const auto camera = Camera(0, 0, 1, 0);
    const History before{{41, &channel, {640, 360}, true}, 1, camera};
    const Stamp now{42, &channel, {640, 360}, true};
    CHECK(HistoryResetReason({}, now, 1, camera, camera, ResetReason::None) ==
          ResetReason::FirstUse);
    for (auto cause :
         {ResetReason::Fallback, ResetReason::SettingChange, ResetReason::VulkanFailure})
        CHECK(HistoryResetReason(before, now, 1, camera, camera, cause) == cause);
    auto changed = now;
    changed.extent = {1280, 720};
    CHECK(HistoryResetReason(before, changed, 1, camera, camera, ResetReason::None) ==
          ResetReason::ExtentChange);
    CHECK(HistoryResetReason(before, now, 2, camera, camera, ResetReason::None) ==
          ResetReason::ScaleChange);
    changed = now;
    changed.channel = &other;
    CHECK(HistoryResetReason(before, changed, 1, camera, camera, ResetReason::None) ==
          ResetReason::ChannelChange);
    changed = now;
    ++changed.frame;
    CHECK(HistoryResetReason(before, changed, 1, camera, camera, ResetReason::None) ==
          ResetReason::FrameDiscontinuity);
    const auto discontinuous = Camera(0.1f, 0, 1, 0);
    CHECK(HistoryResetReason(before, now, 1, discontinuous, discontinuous, ResetReason::None) ==
          ResetReason::CameraDiscontinuity);
    CHECK(HistoryResetReason(before, now, 1, {}, camera, ResetReason::None) ==
          ResetReason::InvalidCamera);
    auto invalid = camera;
    invalid[0] = std::numeric_limits<float>::quiet_NaN();
    CHECK(HistoryResetReason(before, now, 1, invalid, camera, ResetReason::None) ==
          ResetReason::InvalidCamera);
    CHECK(std::string_view{ResetName(ResetReason::CameraCut)} == "camera-cut");
}

TEST_CASE("SGSR2 history follows its output extent as well as the render extent",
          "[video_core][oot_temporal]") {
    int channel{};
    const Stamp same{41, &channel, {960, 540}, true, {960, 540}};
    Stamp now{42, &channel, {960, 540}, true, {960, 540}};
    CHECK(StreamResetReason(same, 1, now, 1, ResetReason::None) == ResetReason::None);
    // Only the output grows (the history is kept at the output): a new history.
    now.output = {1920, 1080};
    CHECK(StreamResetReason(same, 1, now, 1, ResetReason::None) == ResetReason::ExtentChange);
    // A pending invalidation (the setting that caused the change) is reported first.
    CHECK(StreamResetReason(same, 1, now, 1, ResetReason::SettingChange) ==
          ResetReason::SettingChange);
    // Frames at the same render and output extents continue the history.
    const Stamp upscaled{42, &channel, {960, 540}, true, {1920, 1080}};
    const Stamp next{43, &channel, {960, 540}, true, {1920, 1080}};
    CHECK(StreamResetReason(upscaled, 1, next, 1, ResetReason::None) == ResetReason::None);
    // And back.
    const Stamp back{44, &channel, {960, 540}, true, {960, 540}};
    CHECK(StreamResetReason(next, 1, back, 1, ResetReason::None) == ResetReason::ExtentChange);
    // The inputs' association does not look at the output.
    const Stamp output{42, &channel, {1920, 1080}, true};
    const Stamp input{42, &channel, {1920, 1080}, true, {3840, 2160}};
    CHECK(Association(output, input, input, input) == nullptr);
}

TEST_CASE("SGSR2 writes 1x to 2x the render resolution on each axis",
          "[video_core][oot_temporal]") {
    CHECK(SupportedOutput({960, 540}, {960, 540}));
    CHECK(SupportedOutput({960, 540}, {1920, 1080}));
    CHECK(SupportedOutput({1280, 720}, {1920, 1080}));
    CHECK_FALSE(SupportedOutput({960, 540}, {1921, 1080}));
    CHECK_FALSE(SupportedOutput({960, 540}, {1920, 1081}));
    CHECK_FALSE(SupportedOutput({960, 540}, {959, 540}));
    CHECK_FALSE(SupportedOutput({960, 540}, {960, 539}));
}

TEST_CASE("SGSR2 writes the full size only from a smaller scene and within the screen",
          "[video_core][oot_temporal]") {
    // Handheld at 0.5x and 0.75x on a 1080p screen.
    CHECK(FullSizeRefusal({960, 540}, {1920, 1080}, {1920, 1080}) == nullptr);
    CHECK(FullSizeRefusal({1440, 810}, {1920, 1080}, {1920, 1080}) == nullptr);
    CHECK(FullSizeRefusal({960, 540}, {1920, 1080}, {2560, 1440}) == nullptr);
    // 1x, above 1x and below 0.5x: nothing to upscale, or more than SGSR2 is made for.
    CHECK(FullSizeRefusal({1920, 1080}, {1920, 1080}, {1920, 1080}) != nullptr);
    CHECK(FullSizeRefusal({3840, 2160}, {1920, 1080}, {3840, 2160}) != nullptr);
    CHECK(FullSizeRefusal({480, 270}, {1920, 1080}, {1920, 1080}) != nullptr);
    // Docked on a 1080p screen, or a screen area a little short of the full size.
    CHECK(FullSizeRefusal({1280, 720}, {2560, 1440}, {1920, 1080}) != nullptr);
    CHECK(FullSizeRefusal({960, 540}, {1920, 1080}, {1918, 1080}) != nullptr);
    CHECK(FullSizeRefusal({960, 540}, {1920, 1080}, {0, 0}) != nullptr);
}

TEST_CASE("A full-size output skips the window filter only when its crop covers the screen",
          "[video_core][oot_temporal]") {
    CHECK(CoversScreen({1920, 1080}, {1920, 1080}));
    CHECK(CoversScreen({2560, 1440}, {1920, 1080}));
    CHECK_FALSE(CoversScreen({1920, 1080}, {2400, 1080}));
    CHECK_FALSE(CoversScreen({1920, 1080}, {1920, 1200}));
    CHECK_FALSE(CoversScreen({1920, 1080}, {0, 0}));
}

TEST_CASE("SGSR2 Vulkan failures latch once and success clears only an unlatched streak",
          "[video_core][oot_temporal]") {
    FailureLatch state;
    CHECK_FALSE(state.OnVulkanFailure());
    CHECK_FALSE(state.OnVulkanFailure());
    CHECK_FALSE(state.latched);
    state.OnSuccess();
    CHECK(state.failures == 0);
    CHECK_FALSE(state.OnVulkanFailure());
    CHECK_FALSE(state.OnVulkanFailure());
    CHECK(state.OnVulkanFailure());
    CHECK(state.latched);
    CHECK_FALSE(state.OnVulkanFailure());
    state.OnSuccess();
    CHECK(state.latched); // Session latch survives setting changes/success callbacks.
}

TEST_CASE("OoT temporal views survive frame retirement until their last GPU use",
          "[video_core][oot_temporal][lifetime]") {
    // Reproduce the old policy retiring a still-referenced handle with no GPU progress.
    VideoCommon::DelayedDestructionRing<std::shared_ptr<int>, 8> old_ring;
    auto old_view = std::make_shared<int>(1);
    std::weak_ptr<int> old_descriptor = old_view;
    old_ring.Push(std::move(old_view));
    for (unsigned frame = 0; frame < 8; ++frame)
        old_ring.Tick();
    CHECK(old_descriptor.expired());

    VideoCommon::GpuTickRetirement<std::shared_ptr<int>> retired;
    auto image = std::make_shared<int>(1);
    std::weak_ptr<int> queued_descriptor = image;
    retired.Retire(12, std::move(image));
    // More than the texture cache's eight-frame ring, while the worker/GPU is behind.
    for (unsigned frame = 0; frame < 32; ++frame) {
        retired.Collect([](auto tick) { return tick <= 11; });
        CHECK_FALSE(queued_descriptor.expired());
    }
    retired.Collect([](auto tick) { return tick <= 12; });
    CHECK(queued_descriptor.expired());
}

TEST_CASE("OoT retired view generations release by completion rather than insertion order",
          "[video_core][oot_temporal][lifetime]") {
    VideoCommon::GpuTickRetirement<std::unique_ptr<int>> retired;
    // Exercise move-only Vulkan-style owners and out-of-order last-use ticks.
    retired.Retire(20, std::make_unique<int>(1));
    retired.Retire(10, std::make_unique<int>(2));
    unsigned visited{};
    retired.Collect([&](auto tick) {
        ++visited;
        return tick <= 10;
    });
    CHECK(visited == 2);
    visited = 0;
    retired.Collect([&](auto tick) {
        ++visited;
        CHECK(tick == 20);
        return tick <= 20;
    });
    CHECK(visited == 1);
    retired.Collect([](auto) {
        CHECK(false);
        return true;
    });
}
