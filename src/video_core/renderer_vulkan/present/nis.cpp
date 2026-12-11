// SPDX-FileCopyrightText: Copyright 2026 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>

#include "common/common_types.h"
#include "common/div_ceil.h"
#include "common/settings.h"

#include "video_core/host_shaders/vulkan_nis_scaler_fp16_comp_spv.h"
#include "video_core/host_shaders/vulkan_nis_scaler_fp32_comp_spv.h"
#include "video_core/host_shaders/vulkan_nis_sharpen_comp_spv.h"
#include "video_core/nis.h"
#include "video_core/renderer_vulkan/present/nis.h"
#include "video_core/renderer_vulkan/present/util.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_shader_util.h"
#include "video_core/vulkan_common/vulkan_device.h"

namespace Vulkan {

namespace {

vk::Image CreateCoefLutImage(MemoryAllocator& allocator) {
    const VkImageCreateInfo ci{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R32G32B32A32_SFLOAT,
        .extent =
            {
                .width = ::NIS::COEF_TEXTURE_WIDTH,
                .height = ::NIS::COEF_TEXTURE_HEIGHT,
                .depth = 1,
            },
        .mipLevels = 1,
        .arrayLayers = 1,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_TRANSFER_DST_BIT | VK_IMAGE_USAGE_SAMPLED_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    };
    return allocator.CreateImage(ci);
}

VkImageMemoryBarrier MakeImageBarrier(VkImage image, VkAccessFlags src_access,
                                      VkAccessFlags dst_access) {
    return VkImageMemoryBarrier{
        .sType = VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER,
        .pNext = nullptr,
        .srcAccessMask = src_access,
        .dstAccessMask = dst_access,
        .oldLayout = VK_IMAGE_LAYOUT_GENERAL,
        .newLayout = VK_IMAGE_LAYOUT_GENERAL,
        .srcQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED,
        .image = image,
        .subresourceRange =
            {
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = 0,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = 1,
            },
    };
}

} // namespace

NIS::NIS(const Device& device, MemoryAllocator& memory_allocator, size_t image_count,
         VkExtent2D extent)
    : m_memory_allocator{memory_allocator}, m_image_count{image_count},
      m_extent{.width = (std::max)(extent.width, 1u), .height = (std::max)(extent.height, 1u)} {
    CreateImages(device);
    CreateSamplers(device);
    CreateShaders(device);
    CreateDescriptorPool(device);
    CreateDescriptorSetLayout(device);
    CreateDescriptorSets(device);
    CreatePipelineLayout(device);
    CreatePipelines(device);
}

NIS::~NIS() = default;

void NIS::CreateImages(const Device& device) {
    m_coef_scale_image = CreateCoefLutImage(m_memory_allocator);
    m_coef_scale_view =
        CreateWrappedImageView(device, m_coef_scale_image, VK_FORMAT_R32G32B32A32_SFLOAT);

    m_coef_usm_image = CreateCoefLutImage(m_memory_allocator);
    m_coef_usm_view =
        CreateWrappedImageView(device, m_coef_usm_image, VK_FORMAT_R32G32B32A32_SFLOAT);

    m_dynamic_images.resize(m_image_count);
    for (auto& images : m_dynamic_images) {
        images.image =
            CreateWrappedImage(m_memory_allocator, m_extent, VK_FORMAT_R16G16B16A16_SFLOAT);
        images.image_view =
            CreateWrappedImageView(device, images.image, VK_FORMAT_R16G16B16A16_SFLOAT);
    }
}

void NIS::CreateSamplers(const Device& device) {
    m_linear_sampler = CreateBilinearSampler(device, VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE);
    m_nearest_sampler = CreateNearestNeighborSampler(device);
}

void NIS::CreateShaders(const Device& device) {
    if (device.IsHostFloat16Supported()) {
        m_scaler_shader = BuildShader(device, VULKAN_NIS_SCALER_FP16_COMP_SPV);
        m_scaler_block_height = ::NIS::SCALER_BLOCK_HEIGHT_FP16;
    } else {
        m_scaler_shader = BuildShader(device, VULKAN_NIS_SCALER_FP32_COMP_SPV);
        m_scaler_block_height = ::NIS::SCALER_BLOCK_HEIGHT_FP32;
    }
    m_sharpen_shader = BuildShader(device, VULKAN_NIS_SHARPEN_COMP_SPV);
}

void NIS::CreateDescriptorPool(const Device& device) {
    // Per set: 3 combined image samplers (in_texture, coef_scaler, coef_usm) + 1 storage image.
    const std::array<VkDescriptorPoolSize, 2> pool_sizes{{
        {
            .type = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            .descriptorCount = static_cast<u32>(3 * m_image_count),
        },
        {
            .type = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            .descriptorCount = static_cast<u32>(m_image_count),
        },
    }};
    m_descriptor_pool = device.GetLogical().CreateDescriptorPool(VkDescriptorPoolCreateInfo{
        .sType = VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .maxSets = static_cast<u32>(m_image_count),
        .poolSizeCount = static_cast<u32>(pool_sizes.size()),
        .pPoolSizes = pool_sizes.data(),
    });
}

void NIS::CreateDescriptorSetLayout(const Device& device) {
    m_descriptor_set_layout = CreateWrappedDescriptorSetLayout(
        device,
        {
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
            VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        },
        VK_SHADER_STAGE_COMPUTE_BIT);
}

void NIS::CreateDescriptorSets(const Device& device) {
    const VkDescriptorSetLayout layout = *m_descriptor_set_layout;
    for (auto& images : m_dynamic_images) {
        images.descriptor_sets = CreateWrappedDescriptorSets(m_descriptor_pool, layout);

        const VkDescriptorImageInfo out_info{
            .sampler = VK_NULL_HANDLE,
            .imageView = *images.image_view,
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
        const VkDescriptorImageInfo scale_info{
            .sampler = *m_nearest_sampler,
            .imageView = *m_coef_scale_view,
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        };
        const VkDescriptorImageInfo usm_info{
            .sampler = *m_nearest_sampler,
            .imageView = *m_coef_usm_view,
            .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
        };

        const std::array<VkWriteDescriptorSet, 3> writes{{
            {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = images.descriptor_sets[0],
                .dstBinding = 1,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_STORAGE_IMAGE,
                .pImageInfo = &out_info,
                .pBufferInfo = nullptr,
                .pTexelBufferView = nullptr,
            },
            {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = images.descriptor_sets[0],
                .dstBinding = 2,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &scale_info,
                .pBufferInfo = nullptr,
                .pTexelBufferView = nullptr,
            },
            {
                .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
                .pNext = nullptr,
                .dstSet = images.descriptor_sets[0],
                .dstBinding = 3,
                .dstArrayElement = 0,
                .descriptorCount = 1,
                .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
                .pImageInfo = &usm_info,
                .pBufferInfo = nullptr,
                .pTexelBufferView = nullptr,
            },
        }};
        device.GetLogical().UpdateDescriptorSets(writes, {});
    }
}

void NIS::CreatePipelineLayout(const Device& device) {
    const VkPushConstantRange range{
        .stageFlags = VK_SHADER_STAGE_COMPUTE_BIT,
        .offset = 0,
        .size = sizeof(::NIS::Config),
    };
    const VkPipelineLayoutCreateInfo ci{
        .sType = VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .setLayoutCount = 1,
        .pSetLayouts = m_descriptor_set_layout.address(),
        .pushConstantRangeCount = 1,
        .pPushConstantRanges = &range,
    };
    m_pipeline_layout = device.GetLogical().CreatePipelineLayout(ci);
}

void NIS::CreatePipelines(const Device& device) {
    m_scaler_pipeline = CreateWrappedComputePipeline(device, m_pipeline_layout, *m_scaler_shader);
    m_sharpen_pipeline = CreateWrappedComputePipeline(device, m_pipeline_layout, *m_sharpen_shader);
}

void NIS::UploadResources(const Device& device, Scheduler& scheduler) {
    if (m_resources_ready) {
        return;
    }
    m_resources_ready = true;

    const VkExtent2D lut_extent{
        .width = ::NIS::COEF_TEXTURE_WIDTH,
        .height = ::NIS::COEF_TEXTURE_HEIGHT,
    };
    UploadImage(device, m_memory_allocator, scheduler, m_coef_scale_image, lut_extent,
                VK_FORMAT_R32G32B32A32_SFLOAT, ::NIS::CoefScaleData());
    UploadImage(device, m_memory_allocator, scheduler, m_coef_usm_image, lut_extent,
                VK_FORMAT_R32G32B32A32_SFLOAT, ::NIS::CoefUsmData());

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([&](vk::CommandBuffer cmdbuf) {
        for (auto& images : m_dynamic_images) {
            ClearColorImage(cmdbuf, *images.image);
        }
    });
    scheduler.Finish();
}

void NIS::UpdateInputDescriptor(const Device& device, VkImageView source_image_view,
                                size_t image_index) {
    const VkDescriptorImageInfo image_info{
        .sampler = *m_linear_sampler,
        .imageView = source_image_view,
        .imageLayout = VK_IMAGE_LAYOUT_GENERAL,
    };
    const VkWriteDescriptorSet write{
        .sType = VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET,
        .pNext = nullptr,
        .dstSet = m_dynamic_images[image_index].descriptor_sets[0],
        .dstBinding = 0,
        .dstArrayElement = 0,
        .descriptorCount = 1,
        .descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,
        .pImageInfo = &image_info,
        .pBufferInfo = nullptr,
        .pTexelBufferView = nullptr,
    };
    device.GetLogical().UpdateDescriptorSets(std::array{write}, {});
}

VkImageView NIS::Draw(const Device& device, Scheduler& scheduler, size_t image_index,
                      VkImage source_image, VkImageView source_image_view,
                      VkExtent2D input_image_extent, Common::Rectangle<f32>& crop_rect) {
    const f32 sharpness =
        ::NIS::SharpnessFromSlider(Settings::values.fsr_sharpening_slider.GetValue());
    const ::NIS::Plan plan = ::NIS::BuildPlan(input_image_extent.width, input_image_extent.height,
                                              m_extent.width, m_extent.height, crop_rect,
                                              sharpness);
    if (plan.mode == ::NIS::Mode::Skip) {
        return source_image_view;
    }

    UploadResources(device, scheduler);
    UpdateInputDescriptor(device, source_image_view, image_index);

    Images& images = m_dynamic_images[image_index];
    const VkImage output_image = *images.image;
    const VkDescriptorSet descriptor_set = images.descriptor_sets[0];
    const VkPipelineLayout pipeline_layout = *m_pipeline_layout;
    const ::NIS::Config config = plan.config;

    VkPipeline pipeline{};
    u32 groups_x{};
    u32 groups_y{};
    if (plan.mode == ::NIS::Mode::Sharpen) {
        pipeline = *m_sharpen_pipeline;
        groups_x = Common::DivCeil(m_extent.width, ::NIS::SHARPEN_BLOCK_WIDTH);
        groups_y = Common::DivCeil(m_extent.height, ::NIS::SHARPEN_BLOCK_HEIGHT);
    } else {
        pipeline = *m_scaler_pipeline;
        groups_x = Common::DivCeil(m_extent.width, ::NIS::SCALER_BLOCK_WIDTH);
        groups_y = Common::DivCeil(m_extent.height, m_scaler_block_height);
    }

    scheduler.RequestOutsideRenderPassOperationContext();
    scheduler.Record([=](vk::CommandBuffer cmdbuf) {
        const std::array<VkImageMemoryBarrier, 2> pre_barriers{{
            MakeImageBarrier(source_image,
                             VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                             VK_ACCESS_SHADER_READ_BIT),
            MakeImageBarrier(output_image,
                             VK_ACCESS_SHADER_READ_BIT | VK_ACCESS_SHADER_WRITE_BIT |
                                 VK_ACCESS_TRANSFER_WRITE_BIT,
                             VK_ACCESS_SHADER_WRITE_BIT),
        }};
        cmdbuf.PipelineBarrier(vk::PIPELINE_STAGE_GRAPHICS_COMPUTE_TRANSFER,
                               VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT, 0, nullptr, nullptr,
                               pre_barriers);

        cmdbuf.BindPipeline(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline);
        cmdbuf.BindDescriptorSets(VK_PIPELINE_BIND_POINT_COMPUTE, pipeline_layout, 0, descriptor_set,
                                  {});
        cmdbuf.PushConstants(pipeline_layout, VK_SHADER_STAGE_COMPUTE_BIT, config);
        cmdbuf.Dispatch(groups_x, groups_y, 1);

        const VkImageMemoryBarrier post_barrier = MakeImageBarrier(
            output_image, VK_ACCESS_SHADER_WRITE_BIT, VK_ACCESS_SHADER_READ_BIT);
        cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                               VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT, 0, post_barrier);
    });

    crop_rect = plan.output_crop;
    return *images.image_view;
}

} // namespace Vulkan
