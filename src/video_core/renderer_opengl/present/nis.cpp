// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <string>

#include "common/div_ceil.h"
#include "common/settings.h"
#include "video_core/host_shaders/nis_common_glsl.h"
#include "video_core/host_shaders/nis_scaler_h.h"
#include "video_core/host_shaders/opengl_nis_scaler_comp.h"
#include "video_core/host_shaders/opengl_nis_sharpen_comp.h"
#include "video_core/nis.h"
#include "video_core/renderer_opengl/gl_shader_manager.h"
#include "video_core/renderer_opengl/gl_shader_util.h"
#include "video_core/renderer_opengl/present/nis.h"
#include "video_core/renderer_opengl/present/util.h"

namespace OpenGL {

NIS::NIS(u32 output_width_, u32 output_height_)
    : width((std::max)(output_width_, 1u)), height((std::max)(output_height_, 1u)) {
    std::string common_source{HostShaders::NIS_COMMON_GLSL};
    ReplaceInclude(common_source, "NIS_Scaler.h", HostShaders::NIS_SCALER_H);

    std::string scaler_source{HostShaders::OPENGL_NIS_SCALER_COMP};
    std::string sharpen_source{HostShaders::OPENGL_NIS_SHARPEN_COMP};
    ReplaceInclude(scaler_source, "nis_common.glsl", common_source);
    ReplaceInclude(sharpen_source, "nis_common.glsl", common_source);

    scaler_comp = CreateProgram(scaler_source, GL_COMPUTE_SHADER);
    sharpen_comp = CreateProgram(sharpen_source, GL_COMPUTE_SHADER);

    linear_sampler = CreateBilinearSampler();
    nearest_sampler = CreateNearestNeighborSampler();

    glBindBuffer(GL_PIXEL_UNPACK_BUFFER, 0);
    glPixelStorei(GL_UNPACK_ROW_LENGTH, 0);

    coef_scale_tex.Create(GL_TEXTURE_2D);
    glTextureStorage2D(coef_scale_tex.handle, 1, GL_RGBA32F, ::NIS::COEF_TEXTURE_WIDTH,
                       ::NIS::COEF_TEXTURE_HEIGHT);
    glTextureSubImage2D(coef_scale_tex.handle, 0, 0, 0, ::NIS::COEF_TEXTURE_WIDTH,
                        ::NIS::COEF_TEXTURE_HEIGHT, GL_RGBA, GL_FLOAT,
                        ::NIS::CoefScaleData().data());

    coef_usm_tex.Create(GL_TEXTURE_2D);
    glTextureStorage2D(coef_usm_tex.handle, 1, GL_RGBA32F, ::NIS::COEF_TEXTURE_WIDTH,
                       ::NIS::COEF_TEXTURE_HEIGHT);
    glTextureSubImage2D(coef_usm_tex.handle, 0, 0, 0, ::NIS::COEF_TEXTURE_WIDTH,
                        ::NIS::COEF_TEXTURE_HEIGHT, GL_RGBA, GL_FLOAT,
                        ::NIS::CoefUsmData().data());

    output_tex.Create(GL_TEXTURE_2D);
    glTextureStorage2D(output_tex.handle, 1, GL_RGBA16F, width, height);

    config_ubo.Create();
    glNamedBufferStorage(config_ubo.handle, sizeof(::NIS::Config), nullptr,
                         GL_DYNAMIC_STORAGE_BIT);
}

NIS::~NIS() = default;

GLuint NIS::Draw(ProgramManager& program_manager, GLuint texture, u32 input_image_width,
                 u32 input_image_height, Common::Rectangle<f32>& crop_rect) {
    const f32 sharpness =
        ::NIS::SharpnessFromSlider(Settings::values.fsr_sharpening_slider.GetValue());
    const ::NIS::Plan plan = ::NIS::BuildPlan(input_image_width, input_image_height, width, height,
                                              crop_rect, sharpness);
    if (plan.mode == ::NIS::Mode::Skip) {
        return texture;
    }

    GLint prev_ubo = 0;
    GLint64 prev_ubo_start = 0;
    GLint64 prev_ubo_size = 0;
    glGetIntegeri_v(GL_UNIFORM_BUFFER_BINDING, 0, &prev_ubo);
    glGetInteger64i_v(GL_UNIFORM_BUFFER_START, 0, &prev_ubo_start);
    glGetInteger64i_v(GL_UNIFORM_BUFFER_SIZE, 0, &prev_ubo_size);

    GLint prev_img_name = 0;
    GLint prev_img_level = 0;
    GLboolean prev_img_layered = GL_FALSE;
    GLint prev_img_layer = 0;
    GLint prev_img_access = GL_READ_ONLY;
    GLint prev_img_format = GL_RGBA8;
    glGetIntegeri_v(GL_IMAGE_BINDING_NAME, 0, &prev_img_name);
    glGetIntegeri_v(GL_IMAGE_BINDING_LEVEL, 0, &prev_img_level);
    glGetBooleani_v(GL_IMAGE_BINDING_LAYERED, 0, &prev_img_layered);
    glGetIntegeri_v(GL_IMAGE_BINDING_LAYER, 0, &prev_img_layer);
    glGetIntegeri_v(GL_IMAGE_BINDING_ACCESS, 0, &prev_img_access);
    glGetIntegeri_v(GL_IMAGE_BINDING_FORMAT, 0, &prev_img_format);

    glNamedBufferSubData(config_ubo.handle, 0, sizeof(plan.config), &plan.config);
    glBindBufferBase(GL_UNIFORM_BUFFER, 0, config_ubo.handle);
    glBindTextureUnit(0, texture);
    glBindSampler(0, linear_sampler.handle);
    glBindImageTexture(0, output_tex.handle, 0, GL_FALSE, 0, GL_WRITE_ONLY, GL_RGBA16F);

    if (plan.mode == ::NIS::Mode::Sharpen) {
        program_manager.BindComputeProgram(sharpen_comp.handle);
        glDispatchCompute(Common::DivCeil(width, ::NIS::SHARPEN_BLOCK_WIDTH),
                          Common::DivCeil(height, ::NIS::SHARPEN_BLOCK_HEIGHT), 1);
    } else {
        glBindTextureUnit(1, coef_scale_tex.handle);
        glBindSampler(1, nearest_sampler.handle);
        glBindTextureUnit(2, coef_usm_tex.handle);
        glBindSampler(2, nearest_sampler.handle);
        program_manager.BindComputeProgram(scaler_comp.handle);
        glDispatchCompute(Common::DivCeil(width, ::NIS::SCALER_BLOCK_WIDTH),
                          Common::DivCeil(height, ::NIS::SCALER_BLOCK_HEIGHT_FP32), 1);
    }

    glMemoryBarrier(GL_TEXTURE_FETCH_BARRIER_BIT | GL_SHADER_IMAGE_ACCESS_BARRIER_BIT);
    program_manager.RestoreGuestCompute();

    if (prev_ubo != 0 && prev_ubo_size > 0) {
        glBindBufferRange(GL_UNIFORM_BUFFER, 0, static_cast<GLuint>(prev_ubo),
                          static_cast<GLintptr>(prev_ubo_start),
                          static_cast<GLsizeiptr>(prev_ubo_size));
    } else {
        glBindBufferBase(GL_UNIFORM_BUFFER, 0, static_cast<GLuint>(prev_ubo));
    }
    glBindImageTexture(0, static_cast<GLuint>(prev_img_name), prev_img_level, prev_img_layered,
                       prev_img_layer, static_cast<GLenum>(prev_img_access),
                       static_cast<GLenum>(prev_img_format));

    crop_rect = plan.output_crop;
    return output_tex.handle;
}

bool NIS::NeedsRecreation(const Common::Rectangle<u32>& screen) const {
    return screen.GetWidth() != width || screen.GetHeight() != height;
}

} // namespace OpenGL
