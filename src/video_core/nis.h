// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <algorithm>
#include <span>

#include "common/common_types.h"
#include "common/math_util.h"

namespace NIS {

/// GPU-side configuration matching NISConfig in NIS_Config.h (112 bytes; fits in Vulkan push
/// constants and OpenGL std140 UBO without padding).
struct Config {
    f32 kDetectRatio{};
    f32 kDetectThres{};
    f32 kMinContrastRatio{};
    f32 kRatioNorm{};

    f32 kContrastBoost{};
    f32 kEps{};
    f32 kSharpStartY{};
    f32 kSharpScaleY{};

    f32 kSharpStrengthMin{};
    f32 kSharpStrengthScale{};
    f32 kSharpLimitMin{};
    f32 kSharpLimitScale{};

    f32 kScaleX{};
    f32 kScaleY{};
    f32 kDstNormX{};
    f32 kDstNormY{};

    f32 kSrcNormX{};
    f32 kSrcNormY{};

    u32 kInputViewportOriginX{};
    u32 kInputViewportOriginY{};
    u32 kInputViewportWidth{};
    u32 kInputViewportHeight{};

    u32 kOutputViewportOriginX{};
    u32 kOutputViewportOriginY{};
    u32 kOutputViewportWidth{};
    u32 kOutputViewportHeight{};

    f32 reserved0{};
    f32 reserved1{};
};
static_assert(sizeof(Config) == 112);

enum class Mode : u32 {
    Skip,    ///< Downscaling or degenerate viewport; bypass NIS and let bilinear adapt handle it.
    Sharpen, ///< 1:1 native resolution; run NVSharpen directional adaptive sharpening.
    Scale,   ///< Upscaling; run NVScaler 6-tap directional scaling + adaptive sharpening.
};

struct Plan {
    Mode mode{Mode::Skip};
    Config config{};
    Common::Rectangle<f32> output_crop{0.0f, 0.0f, 1.0f, 1.0f};
};

/// Coefficient LUT texture dimensions (2 RGBA32F texels wide x 64 phases tall).
constexpr u32 COEF_TEXTURE_WIDTH = 2;
constexpr u32 COEF_TEXTURE_HEIGHT = 64;

/// Workgroup tile geometry used by the NIS compute shaders.
constexpr u32 SCALER_BLOCK_WIDTH = 32;
constexpr u32 SCALER_BLOCK_HEIGHT_FP16 = 24;
constexpr u32 SCALER_BLOCK_HEIGHT_FP32 = 16;
constexpr u32 SHARPEN_BLOCK_WIDTH = 32;
constexpr u32 SHARPEN_BLOCK_HEIGHT = 32;

/// Maps Lichii's reversed 0..200 sharpening slider (200 = 0%, 0 = 100%) to NIS sharpness [0, 1].
constexpr f32 SharpnessFromSlider(int slider) {
    return std::clamp(1.0f - static_cast<f32>(slider) / 200.0f, 0.0f, 1.0f);
}

/// Builds a NIS execution plan for the given input/output sizes, crop rectangle, and sharpness.
/// Handles FlipH/FlipV in crop_rect by running NIS on the unflipped sub-rectangle and preserving
/// any axis flip in output_crop.
Plan BuildPlan(u32 input_texture_width, u32 input_texture_height, u32 output_width,
               u32 output_height, const Common::Rectangle<f32>& crop_rect, f32 sharpness);

/// Raw RGBA32F bytes (2x64) for the 6-tap scaling filter bank (coef_scale).
std::span<const u8> CoefScaleData();

/// Raw RGBA32F bytes (2x64) for the directional unsharp mask filter bank (coef_usm).
std::span<const u8> CoefUsmData();

} // namespace NIS
