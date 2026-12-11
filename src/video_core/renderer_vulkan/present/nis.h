// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <vector>

#include "common/math_util.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

class Device;
class Scheduler;

class NIS {
public:
    explicit NIS(const Device& device, MemoryAllocator& memory_allocator, size_t image_count,
                 VkExtent2D extent);
    ~NIS();

    VkImageView Draw(const Device& device, Scheduler& scheduler, size_t image_index,
                     VkImage source_image, VkImageView source_image_view,
                     VkExtent2D input_image_extent, Common::Rectangle<f32>& crop_rect);

private:
    void CreateImages(const Device& device);
    void CreateSamplers(const Device& device);
    void CreateShaders(const Device& device);
    void CreateDescriptorPool(const Device& device);
    void CreateDescriptorSetLayout(const Device& device);
    void CreateDescriptorSets(const Device& device);
    void CreatePipelineLayout(const Device& device);
    void CreatePipelines(const Device& device);

    void UploadResources(const Device& device, Scheduler& scheduler);
    void UpdateInputDescriptor(const Device& device, VkImageView source_image_view,
                               size_t image_index);

    MemoryAllocator& m_memory_allocator;
    const size_t m_image_count;
    const VkExtent2D m_extent;
    u32 m_scaler_block_height{};

    vk::DescriptorPool m_descriptor_pool;
    vk::DescriptorSetLayout m_descriptor_set_layout;
    vk::PipelineLayout m_pipeline_layout;
    vk::ShaderModule m_scaler_shader;
    vk::ShaderModule m_sharpen_shader;
    vk::Pipeline m_scaler_pipeline;
    vk::Pipeline m_sharpen_pipeline;
    vk::Sampler m_linear_sampler;
    vk::Sampler m_nearest_sampler;

    vk::Image m_coef_scale_image;
    vk::ImageView m_coef_scale_view;
    vk::Image m_coef_usm_image;
    vk::ImageView m_coef_usm_view;

    struct Images {
        vk::DescriptorSets descriptor_sets;
        vk::Image image;
        vk::ImageView image_view;
    };
    std::vector<Images> m_dynamic_images;
    bool m_resources_ready{};
};

} // namespace Vulkan
