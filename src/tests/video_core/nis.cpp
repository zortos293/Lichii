// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <cmath>
#include <cstring>

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include "common/settings_enums.h"
#include "video_core/nis.h"

TEST_CASE("NIS sharpness maps the reversed 0..200 slider to [0, 1]", "[video_core][nis]") {
    CHECK(NIS::SharpnessFromSlider(200) == Catch::Approx(0.0f));
    CHECK(NIS::SharpnessFromSlider(100) == Catch::Approx(0.5f));
    CHECK(NIS::SharpnessFromSlider(25) == Catch::Approx(0.875f));
    CHECK(NIS::SharpnessFromSlider(0) == Catch::Approx(1.0f));
    CHECK(NIS::SharpnessFromSlider(300) == Catch::Approx(0.0f));
    CHECK(NIS::SharpnessFromSlider(-50) == Catch::Approx(1.0f));
}

TEST_CASE("NIS plan selects Scale, Sharpen, or Skip according to viewport ratio",
          "[video_core][nis]") {
    const Common::Rectangle<f32> full_crop{0.0f, 0.0f, 1.0f, 1.0f};

    SECTION("Upscaling 720p to 1440p selects Scale") {
        const auto plan = NIS::BuildPlan(1280, 720, 2560, 1440, full_crop, 0.5f);
        CHECK(plan.mode == NIS::Mode::Scale);
        CHECK(plan.config.kScaleX == Catch::Approx(0.5f));
        CHECK(plan.config.kScaleY == Catch::Approx(0.5f));
        CHECK(plan.config.kSrcNormX == Catch::Approx(1.0f / 1280.0f));
        CHECK(plan.config.kSrcNormY == Catch::Approx(1.0f / 720.0f));
        CHECK(plan.config.kDstNormX == Catch::Approx(1.0f / 2560.0f));
        CHECK(plan.config.kDstNormY == Catch::Approx(1.0f / 1440.0f));
        CHECK(plan.config.kInputViewportOriginX == 0u);
        CHECK(plan.config.kInputViewportOriginY == 0u);
        CHECK(plan.config.kInputViewportWidth == 1280u);
        CHECK(plan.config.kInputViewportHeight == 720u);
        CHECK(plan.config.kOutputViewportWidth == 2560u);
        CHECK(plan.config.kOutputViewportHeight == 1440u);
        CHECK(plan.output_crop == full_crop);
    }

    SECTION("Upscaling >2x (720p to 4K) still selects Scale with populated config") {
        const auto plan = NIS::BuildPlan(1280, 720, 3840, 2160, full_crop, 0.5f);
        CHECK(plan.mode == NIS::Mode::Scale);
        CHECK(plan.config.kScaleX == Catch::Approx(1280.0f / 3840.0f));
        CHECK(plan.config.kScaleY == Catch::Approx(720.0f / 2160.0f));
        CHECK(plan.config.kOutputViewportWidth == 3840u);
        CHECK(plan.config.kOutputViewportHeight == 2160u);
    }

    SECTION("Native 1:1 resolution selects Sharpen") {
        const auto plan = NIS::BuildPlan(1920, 1080, 1920, 1080, full_crop, 0.5f);
        CHECK(plan.mode == NIS::Mode::Sharpen);
        CHECK(plan.config.kScaleX == Catch::Approx(1.0f));
        CHECK(plan.config.kScaleY == Catch::Approx(1.0f));
        CHECK(plan.output_crop == full_crop);
    }

    SECTION("Downscaling on either axis skips NIS and preserves crop") {
        const Common::Rectangle<f32> sub_crop{0.0f, 0.0f, 0.75f, 1.0f};
        const auto both = NIS::BuildPlan(2560, 1440, 1920, 1080, sub_crop, 0.5f);
        CHECK(both.mode == NIS::Mode::Skip);
        CHECK(both.output_crop == sub_crop);

        const auto width_only = NIS::BuildPlan(1920, 720, 1280, 1080, full_crop, 0.5f);
        CHECK(width_only.mode == NIS::Mode::Skip);

        const auto height_only = NIS::BuildPlan(1280, 1440, 1920, 1080, full_crop, 0.5f);
        CHECK(height_only.mode == NIS::Mode::Skip);
    }

    SECTION("Degenerate dimensions or empty crop skip NIS") {
        CHECK(NIS::BuildPlan(0, 720, 1920, 1080, full_crop, 0.5f).mode == NIS::Mode::Skip);
        CHECK(NIS::BuildPlan(1280, 720, 0, 1080, full_crop, 0.5f).mode == NIS::Mode::Skip);
        CHECK(NIS::BuildPlan(1280, 720, 1920, 1080, {0.5f, 0.0f, 0.5f, 1.0f}, 0.5f).mode ==
              NIS::Mode::Skip);
    }
}

TEST_CASE("NIS plan disables sharpening at 0% sharpness while preserving positive sharpness",
          "[video_core][nis]") {
    const Common::Rectangle<f32> full_crop{0.0f, 0.0f, 1.0f, 1.0f};
    const f32 zero_sharpness = NIS::SharpnessFromSlider(200);
    REQUIRE(zero_sharpness == 0.0f);

    SECTION("Scale mode zeroes sharpening strength at 0% and preserves it when positive") {
        const auto zero_plan = NIS::BuildPlan(1280, 720, 2560, 1440, full_crop, zero_sharpness);
        CHECK(zero_plan.mode == NIS::Mode::Scale);
        CHECK(zero_plan.config.kSharpStrengthMin == 0.0f);
        CHECK(zero_plan.config.kSharpStrengthScale == 0.0f);

        const auto sharp_plan = NIS::BuildPlan(1280, 720, 2560, 1440, full_crop, 0.5f);
        CHECK(sharp_plan.mode == NIS::Mode::Scale);
        CHECK(sharp_plan.config.kSharpStrengthScale > 0.0f);
    }

    SECTION("Sharpen mode zeroes sharpening strength at 0% and preserves it when positive") {
        const auto zero_plan = NIS::BuildPlan(1920, 1080, 1920, 1080, full_crop, zero_sharpness);
        CHECK(zero_plan.mode == NIS::Mode::Sharpen);
        CHECK(zero_plan.config.kSharpStrengthMin == 0.0f);
        CHECK(zero_plan.config.kSharpStrengthScale == 0.0f);

        const auto sharp_plan = NIS::BuildPlan(1920, 1080, 1920, 1080, full_crop, 0.5f);
        CHECK(sharp_plan.mode == NIS::Mode::Sharpen);
        CHECK(sharp_plan.config.kSharpStrengthScale > 0.0f);
    }
}

TEST_CASE("NIS plan handles cropped viewports and axis flips", "[video_core][nis]") {
    SECTION("Sub-viewport crop sets origin and viewport size") {
        const Common::Rectangle<f32> crop{160.0f / 1280.0f, 90.0f / 720.0f, 1120.0f / 1280.0f,
                                          630.0f / 720.0f};
        const auto plan = NIS::BuildPlan(1280, 720, 1920, 1080, crop, 0.5f);
        CHECK(plan.mode == NIS::Mode::Scale);
        CHECK(plan.config.kInputViewportOriginX == 160u);
        CHECK(plan.config.kInputViewportOriginY == 90u);
        CHECK(plan.config.kInputViewportWidth == 960u);
        CHECK(plan.config.kInputViewportHeight == 540u);
        CHECK(plan.config.kScaleX == Catch::Approx(0.5f));
        CHECK(plan.config.kScaleY == Catch::Approx(0.5f));
        CHECK(plan.output_crop == Common::Rectangle<f32>(0.0f, 0.0f, 1.0f, 1.0f));
    }

    SECTION("Vertical and horizontal flips are preserved in output_crop") {
        const Common::Rectangle<f32> flipped_v{0.0f, 1.0f, 1.0f, 0.0f};
        const auto plan_v = NIS::BuildPlan(1280, 720, 1920, 1080, flipped_v, 0.5f);
        CHECK(plan_v.mode == NIS::Mode::Scale);
        CHECK(plan_v.config.kInputViewportOriginY == 0u);
        CHECK(plan_v.config.kInputViewportHeight == 720u);
        CHECK(plan_v.output_crop == Common::Rectangle<f32>(0.0f, 1.0f, 1.0f, 0.0f));

        const Common::Rectangle<f32> flipped_both{0.75f, 1.0f, 0.0f, 0.25f};
        const auto plan_both = NIS::BuildPlan(1280, 720, 1920, 1080, flipped_both, 0.5f);
        CHECK(plan_both.mode == NIS::Mode::Scale);
        CHECK(plan_both.config.kInputViewportOriginX == 0u);
        CHECK(plan_both.config.kInputViewportOriginY == 180u);
        CHECK(plan_both.config.kInputViewportWidth == 960u);
        CHECK(plan_both.config.kInputViewportHeight == 540u);
        CHECK(plan_both.output_crop == Common::Rectangle<f32>(1.0f, 1.0f, 0.0f, 0.0f));
    }
}

TEST_CASE("NIS coefficient LUTs have expected dimensions and filter normalization",
          "[video_core][nis]") {
    const auto scale_bytes = NIS::CoefScaleData();
    const auto usm_bytes = NIS::CoefUsmData();
    constexpr size_t expected_bytes =
        NIS::COEF_TEXTURE_WIDTH * NIS::COEF_TEXTURE_HEIGHT * 4 * sizeof(f32);
    REQUIRE(scale_bytes.size() == expected_bytes);
    REQUIRE(usm_bytes.size() == expected_bytes);

    f32 scale_lut[64][8]{};
    f32 usm_lut[64][8]{};
    std::memcpy(scale_lut, scale_bytes.data(), expected_bytes);
    std::memcpy(usm_lut, usm_bytes.data(), expected_bytes);

    // Phase 0 scaling kernel is exact identity on tap 2.
    CHECK(scale_lut[0][2] == Catch::Approx(1.0f));
    CHECK(scale_lut[0][0] == Catch::Approx(0.0f));
    CHECK(scale_lut[0][3] == Catch::Approx(0.0f));

    for (size_t phase = 0; phase < 64; ++phase) {
        f32 scale_sum = 0.0f;
        f32 usm_sum = 0.0f;
        for (size_t tap = 0; tap < 6; ++tap) {
            scale_sum += scale_lut[phase][tap];
            usm_sum += usm_lut[phase][tap];
        }
        CHECK(scale_sum == Catch::Approx(1.0f).margin(0.005f));
        CHECK(usm_sum == Catch::Approx(0.0f).margin(0.005f));
        CHECK(scale_lut[phase][6] == 0.0f);
        CHECK(scale_lut[phase][7] == 0.0f);
    }
}

TEST_CASE("Settings::ScalingFilter::Nis enum value matches Android arrays.xml",
          "[video_core][nis]") {
    CHECK(static_cast<u32>(Settings::ScalingFilter::Nis) == 16u);
}
