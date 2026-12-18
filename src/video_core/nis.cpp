// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cmath>

#include <NIS_Config.h>

#include "video_core/nis.h"

namespace NIS {

namespace {

Config CopyFromSdk(const NISConfig& src) {
    return Config{
        .kDetectRatio = src.kDetectRatio,
        .kDetectThres = src.kDetectThres,
        .kMinContrastRatio = src.kMinContrastRatio,
        .kRatioNorm = src.kRatioNorm,
        .kContrastBoost = src.kContrastBoost,
        .kEps = src.kEps,
        .kSharpStartY = src.kSharpStartY,
        .kSharpScaleY = src.kSharpScaleY,
        .kSharpStrengthMin = src.kSharpStrengthMin,
        .kSharpStrengthScale = src.kSharpStrengthScale,
        .kSharpLimitMin = src.kSharpLimitMin,
        .kSharpLimitScale = src.kSharpLimitScale,
        .kScaleX = src.kScaleX,
        .kScaleY = src.kScaleY,
        .kDstNormX = src.kDstNormX,
        .kDstNormY = src.kDstNormY,
        .kSrcNormX = src.kSrcNormX,
        .kSrcNormY = src.kSrcNormY,
        .kInputViewportOriginX = src.kInputViewportOriginX,
        .kInputViewportOriginY = src.kInputViewportOriginY,
        .kInputViewportWidth = src.kInputViewportWidth,
        .kInputViewportHeight = src.kInputViewportHeight,
        .kOutputViewportOriginX = src.kOutputViewportOriginX,
        .kOutputViewportOriginY = src.kOutputViewportOriginY,
        .kOutputViewportWidth = src.kOutputViewportWidth,
        .kOutputViewportHeight = src.kOutputViewportHeight,
        .reserved0 = src.reserved0,
        .reserved1 = src.reserved1,
    };
}

} // namespace

Plan BuildPlan(u32 input_texture_width, u32 input_texture_height, u32 output_width,
               u32 output_height, const Common::Rectangle<f32>& crop_rect, f32 sharpness) {
    Plan plan{};
    plan.output_crop = crop_rect;

    if (input_texture_width == 0 || input_texture_height == 0 || output_width == 0 ||
        output_height == 0) {
        return plan;
    }

    const bool flip_h = crop_rect.left > crop_rect.right;
    const bool flip_v = crop_rect.top > crop_rect.bottom;

    const f32 norm_left = std::clamp(std::min(crop_rect.left, crop_rect.right), 0.0f, 1.0f);
    const f32 norm_right = std::clamp(std::max(crop_rect.left, crop_rect.right), 0.0f, 1.0f);
    const f32 norm_top = std::clamp(std::min(crop_rect.top, crop_rect.bottom), 0.0f, 1.0f);
    const f32 norm_bottom = std::clamp(std::max(crop_rect.top, crop_rect.bottom), 0.0f, 1.0f);

    const u32 origin_x = std::min(
        static_cast<u32>(std::lround(norm_left * static_cast<f32>(input_texture_width))),
        input_texture_width);
    const u32 origin_y = std::min(
        static_cast<u32>(std::lround(norm_top * static_cast<f32>(input_texture_height))),
        input_texture_height);
    const u32 end_x = std::min(
        static_cast<u32>(std::lround(norm_right * static_cast<f32>(input_texture_width))),
        input_texture_width);
    const u32 end_y = std::min(
        static_cast<u32>(std::lround(norm_bottom * static_cast<f32>(input_texture_height))),
        input_texture_height);

    if (end_x <= origin_x || end_y <= origin_y) {
        return plan;
    }

    const u32 viewport_width = end_x - origin_x;
    const u32 viewport_height = end_y - origin_y;

    // NVScaler's shared-memory tile assumes kScaleX <= 1.0 and kScaleY <= 1.0.
    // Bypass NIS when downscaling on either axis so the bilinear window adapt pass handles it.
    if (viewport_width > output_width || viewport_height > output_height) {
        return plan;
    }

    NISConfig sdk_config{};
    if (viewport_width == output_width && viewport_height == output_height) {
        NVSharpenUpdateConfig(sdk_config, sharpness, origin_x, origin_y, viewport_width,
                              viewport_height, input_texture_width, input_texture_height, 0, 0,
                              NISHDRMode::None);
        plan.mode = Mode::Sharpen;
    } else {
        // NVScalerUpdateConfig populates all fields before returning false for >2x upscaling
        // (kScale < 0.5). NVScaler's tile math remains bounded and valid for arbitrary upscaling.
        NVScalerUpdateConfig(sdk_config, sharpness, origin_x, origin_y, viewport_width,
                             viewport_height, input_texture_width, input_texture_height, 0, 0,
                             output_width, output_height, output_width, output_height,
                             NISHDRMode::None);
        plan.mode = Mode::Scale;
    }

    plan.config = CopyFromSdk(sdk_config);
    if (sharpness <= 0.0f) {
        // Override the SDK's residual dark-pixel strength floor so 0% truly disables sharpening.
        plan.config.kSharpStrengthMin = 0.0f;
        plan.config.kSharpStrengthScale = 0.0f;
    }
    plan.output_crop = Common::Rectangle<f32>{
        flip_h ? 1.0f : 0.0f,
        flip_v ? 1.0f : 0.0f,
        flip_h ? 0.0f : 1.0f,
        flip_v ? 0.0f : 1.0f,
    };
    return plan;
}

std::span<const u8> CoefScaleData() {
    static_assert(sizeof(coef_scale) ==
                  COEF_TEXTURE_WIDTH * COEF_TEXTURE_HEIGHT * 4 * sizeof(f32));
    return {reinterpret_cast<const u8*>(coef_scale), sizeof(coef_scale)};
}

std::span<const u8> CoefUsmData() {
    static_assert(sizeof(coef_usm) == COEF_TEXTURE_WIDTH * COEF_TEXTURE_HEIGHT * 4 * sizeof(f32));
    return {reinterpret_cast<const u8*>(coef_usm), sizeof(coef_usm)};
}

} // namespace NIS
