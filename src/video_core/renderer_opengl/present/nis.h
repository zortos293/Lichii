// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "common/common_types.h"
#include "common/math_util.h"
#include "video_core/renderer_opengl/gl_resource_manager.h"

namespace OpenGL {

class ProgramManager;

class NIS {
public:
    explicit NIS(u32 output_width, u32 output_height);
    ~NIS();

    GLuint Draw(ProgramManager& program_manager, GLuint texture, u32 input_image_width,
                u32 input_image_height, Common::Rectangle<f32>& crop_rect);

    bool NeedsRecreation(const Common::Rectangle<u32>& screen) const;

private:
    const u32 width;
    const u32 height;
    OGLSampler linear_sampler;
    OGLSampler nearest_sampler;
    OGLProgram scaler_comp;
    OGLProgram sharpen_comp;
    OGLTexture coef_scale_tex;
    OGLTexture coef_usm_tex;
    OGLTexture output_tex;
    OGLBuffer config_ubo;
};

} // namespace OpenGL
