// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <array>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <optional>
#include <random>
#include <span>
#include <vector>

#include <boost/container/small_vector.hpp>
#include <catch2/catch_test_macros.hpp>

// Before the Vulkan headers: Xlib defines Success, which NvResult (nvdata.h) declares.
#include "video_core/renderer_vulkan/vk_state_tracker.h"

#include "common/common_types.h"
#include "common/div_ceil.h"
#include "video_core/renderer_vulkan/vk_compute_pass.h"
#include "video_core/renderer_vulkan/vk_descriptor_pool.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/renderer_vulkan/vk_staging_buffer_pool.h"
#include "video_core/renderer_vulkan/vk_update_descriptor.h"
#include "video_core/texture_cache/image_info.h"
#include "video_core/texture_cache/util.h"
#include "video_core/vulkan_common/vulkan_device.h"
#include "video_core/vulkan_common/vulkan_instance.h"
#include "video_core/vulkan_common/vulkan_library.h"
#include "video_core/vulkan_common/vulkan_memory_allocator.h"
#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace {

// A device on any Vulkan driver (lavapipe in CI); the test skips without one.
struct TestDevice {
    TestDevice() {
        library = Vulkan::OpenLibrary();
        if (!library) {
            SKIP("No Vulkan library");
        }
        try {
            instance.emplace(Vulkan::CreateInstance(*library, dld, VK_API_VERSION_1_1));
        } catch (const Vulkan::vk::Exception&) {
            SKIP("No Vulkan instance");
        }
        for (const VkPhysicalDevice physical : instance->EnumeratePhysicalDevices()) {
            try {
                device.emplace(**instance, Vulkan::vk::PhysicalDevice(physical, dld),
                               VK_NULL_HANDLE, dld);
                break;
            } catch (const Vulkan::vk::Exception&) {
                continue;
            }
        }
        if (!device) {
            SKIP("No Vulkan device");
        }
        UNSCOPED_INFO(device->GetDriverName() << " " << device->GetModelName());
    }

    std::shared_ptr<Common::DynamicLibrary> library;
    Vulkan::vk::InstanceDispatch dld;
    std::optional<Vulkan::vk::Instance> instance;
    std::optional<Vulkan::Device> device;
};

struct Transcoder {
    explicit Transcoder(const Vulkan::Device& device_)
        : device{device_}, allocator{device}, scheduler{device, state_tracker},
          staging{device, allocator, scheduler}, descriptor_pool{device, scheduler},
          queue{device, Vulkan::UpdateDescriptorQueue::COMPUTE_FRAME_PAYLOAD_SIZE},
          decoder{device, scheduler, descriptor_pool, staging, queue, allocator},
          encoder{device, scheduler, descriptor_pool, queue} {}

    // The blocks TextureCacheRuntime::TranscodeAstcToBcn uploads, decoded `batch` layers at a
    // time: one group of layers per call, and a staging buffer for each, where the texture cache
    // uses the same one for every group. `decode` holds `views` (one per level) and may still
    // be read by an earlier transcode's encode when `decode_used`. Bytes the encoder does not
    // write keep `fill`. Read gives the blocks, after a Finish.
    struct Group {
        u32 base;
        u32 count;
        Vulkan::BcBlockPlan plan;
        Vulkan::StagingBufferRef output;
    };
    struct Recorded {
        Vulkan::BcBlockPlan whole;
        std::vector<Group> groups;
        u8 fill;
    };
    Recorded RecordIn(const VideoCommon::ImageInfo& info, std::span<const u8> guest, VkImage decode,
                      std::span<const Vulkan::vk::ImageView> views, u32 batch, bool bc3, u8 fill,
                      bool decode_used, const VideoCommon::ImageInfo* host = nullptr) {
        // `host`: the shape the blocks are encoded at, when it is not the guest's.
        const VideoCommon::ImageInfo& shape = host != nullptr ? *host : info;
        const u32 levels = static_cast<u32>(shape.resources.levels);
        const u32 layers = static_cast<u32>(info.resources.layers);
        const u64 block_bytes = bc3 ? 16 : 8;
        Vulkan::StagingBufferRef map =
            staging.Request(guest.size(), Vulkan::MemoryUsage::Upload, true);
        std::memcpy(map.mapped_span.data(), guest.data(), guest.size());

        const auto swizzles = VideoCommon::FullUploadSwizzles(info);
        std::vector<Group> groups;
        for (u32 base = 0; base < layers; base += batch) {
            const u32 count = (std::min)(batch, layers - base);
            Group group{.base = base,
                        .count = count,
                        .plan = Vulkan::MakeBcBlockPlan(shape, levels, block_bytes, base, count),
                        .output = {}};
            group.output =
                staging.Request(group.plan.total, Vulkan::MemoryUsage::Download, true);
            std::memset(group.output.mapped_span.data(), fill, group.plan.total);
            Vulkan::TranscodeAstcLayers(decoder, encoder, info, guest.size(), map, swizzles,
                                        decode, views, group.base, group.count, bc3,
                                        group.output.buffer, group.output.offset, group.plan.total,
                                        group.plan.level_offsets, group.plan.layer_bytes,
                                        decode_used, base + group.count >= layers,
                                        shape.size.width, shape.size.height);
            groups.push_back(std::move(group));
        }
        scheduler.Record([](Vulkan::vk::CommandBuffer cmdbuf) {
            const VkMemoryBarrier barrier{
                .sType = VK_STRUCTURE_TYPE_MEMORY_BARRIER,
                .pNext = nullptr,
                .srcAccessMask = VK_ACCESS_SHADER_WRITE_BIT,
                .dstAccessMask = VK_ACCESS_HOST_READ_BIT,
            };
            cmdbuf.PipelineBarrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                                   VK_PIPELINE_STAGE_HOST_BIT, 0, barrier);
        });
        staging.FreeDeferred(map);
        return {.whole = Vulkan::MakeBcBlockPlan(shape, levels, block_bytes, 0, layers),
                .groups = std::move(groups),
                .fill = fill};
    }

    std::vector<u8> Read(Recorded& recorded) {
        // Each group's blocks land where the whole array's layout holds its layers.
        const Vulkan::BcBlockPlan& whole = recorded.whole;
        std::vector<u8> result(whole.total, recorded.fill);
        for (const Group& group : recorded.groups) {
            for (size_t level = 0; level < whole.level_offsets.size(); ++level) {
                std::memcpy(result.data() + whole.level_offsets[level] +
                                whole.layer_bytes[level] * group.base,
                            group.output.mapped_span.data() + group.plan.level_offsets[level],
                            group.plan.layer_bytes[level] * group.count);
            }
        }
        for (Group& group : recorded.groups) {
            staging.FreeDeferred(group.output);
        }
        return result;
    }

    struct Decode {
        Vulkan::vk::Image image;
        std::vector<Vulkan::vk::ImageView> views;
    };
    Decode MakeDecode(u32 width, u32 height, u32 levels, u32 layers) {
        Vulkan::vk::Image decode = allocator.CreateImage(VkImageCreateInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .imageType = VK_IMAGE_TYPE_2D,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .extent = {width, height, 1},
            .mipLevels = levels,
            .arrayLayers = layers,
            .samples = VK_SAMPLE_COUNT_1_BIT,
            .tiling = VK_IMAGE_TILING_OPTIMAL,
            .usage = VK_IMAGE_USAGE_STORAGE_BIT,
            .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
            .queueFamilyIndexCount = 0,
            .pQueueFamilyIndices = nullptr,
            .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
        });
        std::vector<Vulkan::vk::ImageView> views;
        for (u32 level = 0; level < levels; ++level) {
            views.push_back(device.GetLogical().CreateImageView(VkImageViewCreateInfo{
                .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
                .pNext = nullptr,
                .flags = 0,
                .image = *decode,
                .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
                .format = VK_FORMAT_R8G8B8A8_UNORM,
                .components{},
                .subresourceRange{
                    .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                    .baseMipLevel = level,
                    .levelCount = 1,
                    .baseArrayLayer = 0,
                    .layerCount = VK_REMAINING_ARRAY_LAYERS,
                },
            }));
        }
        return {.image = std::move(decode), .views = std::move(views)};
    }

    std::vector<u8> Run(const VideoCommon::ImageInfo& info, std::span<const u8> guest, u32 batch,
                        bool bc3, u8 fill, const VideoCommon::ImageInfo* host = nullptr) {
        const Decode decode = MakeDecode(info.size.width, info.size.height,
                                         static_cast<u32>(info.resources.levels), batch);
        Recorded recorded = RecordIn(info, guest, *decode.image, decode.views, batch, bc3, fill,
                                     false, host);
        scheduler.Finish();
        return Read(recorded);
    }

    const Vulkan::Device& device;
    Vulkan::MemoryAllocator allocator;
    Vulkan::StateTracker state_tracker;
    Vulkan::Scheduler scheduler;
    Vulkan::StagingBufferPool staging;
    Vulkan::DescriptorPool descriptor_pool;
    Vulkan::ComputePassDescriptorQueue queue;
    Vulkan::ASTCDecoderPass decoder;
    Vulkan::BcEncoderPass encoder;
};

// Block-linear ASTC 4x4 data: void-extent blocks of random colours mixed with random blocks, so
// the decoder takes both its constant and its error paths and the encoder sees varied texels.
std::vector<u8> GuestAstc(size_t size) {
    std::mt19937 rng{2365};
    std::vector<u8> data(size);
    for (size_t block = 0; block + 16 <= size; block += 16) {
        for (size_t i = 0; i < 16; ++i) {
            data[block + i] = static_cast<u8>(rng());
        }
        if (rng() % 2 == 0) {
            constexpr u8 void_extent[8]{0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
            std::memcpy(&data[block], void_extent, sizeof(void_extent));
        }
    }
    return data;
}

} // Anonymous namespace

// #2365: an array larger than the free pool decodes a few layers at a time on every GPU. The
// encoded blocks must not depend on how many layers each batch takes.
TEST_CASE("ASTC to BCn: a batched decode encodes the same bytes as the whole array",
          "[astc_bcn_batches]") {
    TestDevice test;
    Transcoder transcoder(*test.device);

    VideoCommon::ImageInfo info;
    info.format = VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {70, 38, 1};
    info.block = {0, 4, 0};
    info.resources.levels = 7;
    info.resources.layers = 5;
    info.layer_stride = VideoCommon::CalculateLayerStride(info);
    info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
    const std::vector<u8> guest = GuestAstc(VideoCommon::CalculateGuestSizeInBytes(info));

    for (const bool bc3 : {false, true}) {
        INFO("bc3 " << bc3);
        const std::vector<u8> whole = transcoder.Run(info, guest, 5, bc3, 0xCD);
        // Different fills: a byte the encoder skipped differs between the two runs.
        REQUIRE(transcoder.Run(info, guest, 5, bc3, 0x5A) == whole);
        for (const u32 batch : {1U, 2U, 3U}) {
            INFO("batch " << batch);
            CHECK(transcoder.Run(info, guest, batch, bc3, 0x5A) == whole);
        }
    }
}

TEST_CASE("ASTC to BCn: reused oversized persistent scratch matches exact-size decode",
          "[astc_bcn_batches]") {
    TestDevice test;
    Transcoder transcoder(*test.device);

    auto make_info = [](u32 width, u32 height, s32 levels, s32 layers) {
        VideoCommon::ImageInfo info;
        info.format = VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM;
        info.type = VideoCommon::ImageType::e2D;
        info.size = {width, height, 1};
        info.block = {0, 4, 0};
        info.resources.levels = levels;
        info.resources.layers = layers;
        info.layer_stride = VideoCommon::CalculateLayerStride(info);
        info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
        return info;
    };

    const VideoCommon::ImageInfo info_a = make_info(70, 38, 7, 5);
    const VideoCommon::ImageInfo info_b = make_info(130, 94, 8, 1);
    const std::vector<u8> guest_a = GuestAstc(VideoCommon::CalculateGuestSizeInBytes(info_a));
    std::vector<u8> guest_b = GuestAstc(VideoCommon::CalculateGuestSizeInBytes(info_b));
    for (size_t i = 0; i < guest_b.size(); ++i) {
        guest_b[i] ^= static_cast<u8>(i * 37 + 11);
    }

    constexpr u32 ScratchSize = 256;
    constexpr u32 ScratchLevels = 9;
    constexpr u32 ScratchLayers = 2;
    const Vulkan::vk::Image scratch = transcoder.allocator.CreateImage(VkImageCreateInfo{
        .sType = VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO,
        .pNext = nullptr,
        .flags = 0,
        .imageType = VK_IMAGE_TYPE_2D,
        .format = VK_FORMAT_R8G8B8A8_UNORM,
        .extent = {ScratchSize, ScratchSize, 1},
        .mipLevels = ScratchLevels,
        .arrayLayers = ScratchLayers,
        .samples = VK_SAMPLE_COUNT_1_BIT,
        .tiling = VK_IMAGE_TILING_OPTIMAL,
        .usage = VK_IMAGE_USAGE_STORAGE_BIT,
        .sharingMode = VK_SHARING_MODE_EXCLUSIVE,
        .queueFamilyIndexCount = 0,
        .pQueueFamilyIndices = nullptr,
        .initialLayout = VK_IMAGE_LAYOUT_UNDEFINED,
    });
    std::vector<Vulkan::vk::ImageView> views;
    for (u32 level = 0; level < ScratchLevels; ++level) {
        views.push_back(transcoder.device.GetLogical().CreateImageView(VkImageViewCreateInfo{
            .sType = VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO,
            .pNext = nullptr,
            .flags = 0,
            .image = *scratch,
            .viewType = VK_IMAGE_VIEW_TYPE_2D_ARRAY,
            .format = VK_FORMAT_R8G8B8A8_UNORM,
            .components{},
            .subresourceRange{
                .aspectMask = VK_IMAGE_ASPECT_COLOR_BIT,
                .baseMipLevel = level,
                .levelCount = 1,
                .baseArrayLayer = 0,
                .layerCount = VK_REMAINING_ARRAY_LAYERS,
            },
        }));
    }

    bool scratch_initialized = false;
    for (const bool bc3 : {false, true}) {
        INFO("bc3 " << bc3);
        const std::vector<u8> expected_a = transcoder.Run(info_a, guest_a, 5, bc3, 0xCD);
        const std::vector<u8> expected_b = transcoder.Run(info_b, guest_b, 1, bc3, 0xCD);

        // Both textures back-to-back through the same scratch image, two layers of it a group for
        // the five-layer array. The second is recorded before anything waits for the first.
        auto recorded_a = transcoder.RecordIn(info_a, guest_a, *scratch, views, ScratchLayers, bc3,
                                              0x5A, scratch_initialized);
        scratch_initialized = true;
        auto recorded_b = transcoder.RecordIn(info_b, guest_b, *scratch, views, 1, bc3, 0x5A,
                                              scratch_initialized);
        transcoder.scheduler.Finish();
        const std::vector<u8> actual_a = transcoder.Read(recorded_a);
        const std::vector<u8> actual_b = transcoder.Read(recorded_b);
        CHECK(actual_a == expected_a);
        CHECK(actual_b == expected_b);
    }
}

// #3369: title 1's 1365x1365x90 terrain arrays asked for 214 MiB of staging at once while
// decoding ten layers at a time. A group's blocks are a slice of the whole array's blocks.
TEST_CASE("ASTC to BCn: a decode group's block layout is a slice of the whole array's",
          "[astc_bcn_batches]") {
    VideoCommon::ImageInfo info;
    info.format = VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM;
    info.type = VideoCommon::ImageType::e2D;
    info.size = {1365, 1365, 1};
    info.block = {0, 4, 0};
    info.resources.levels = 11;
    info.resources.layers = 90;

    constexpr u32 levels = 11;
    constexpr u32 layers = 90;
    for (const u64 block_bytes : {8ULL, 16ULL}) {
        INFO("block bytes " << block_bytes);
        const Vulkan::BcBlockPlan whole = Vulkan::MakeBcBlockPlan(info, levels, block_bytes, 0, layers);
        REQUIRE(whole.copies.size() == levels);
        REQUIRE(whole.level_offsets.size() == levels);
        // The whole array's blocks are what #3369's log named as 224792640 bytes.
        CHECK(whole.total == 224792640ULL * block_bytes / 16);

        for (const u32 batch : {1U, 10U, 37U, 90U}) {
            INFO("batch " << batch);
            u64 covered = 0;
            for (u32 base = 0; base < layers; base += batch) {
                const u32 count = (std::min)(batch, layers - base);
                const Vulkan::BcBlockPlan group =
                    Vulkan::MakeBcBlockPlan(info, levels, block_bytes, base, count);
                REQUIRE(group.copies.size() == levels);
                CHECK(group.total == whole.total / layers * count);
                covered += count;
                for (u32 level = 0; level < levels; ++level) {
                    const auto& copy = group.copies[level];
                    // One layer's blocks and one row of them are the same in both layouts.
                    CHECK(group.layer_bytes[level] == whole.layer_bytes[level]);
                    CHECK(copy.buffer_size == whole.layer_bytes[level] * count);
                    CHECK(copy.buffer_row_length == whole.copies[level].buffer_row_length);
                    CHECK(copy.buffer_image_height == whole.copies[level].buffer_image_height);
                    CHECK(copy.buffer_offset == group.level_offsets[level]);
                    CHECK(copy.image_extent.width == whole.copies[level].image_extent.width);
                    CHECK(copy.image_extent.height == whole.copies[level].image_extent.height);
                    // The copy names this group's layers of the image.
                    CHECK(copy.image_subresource.base_layer == static_cast<s32>(base));
                    CHECK(copy.image_subresource.num_layers == static_cast<s32>(count));
                    CHECK(copy.image_subresource.base_level == static_cast<s32>(level));
                    if (level != 0) {
                        CHECK(group.level_offsets[level] ==
                              group.level_offsets[level - 1] + group.layer_bytes[level - 1] * count);
                    }
                }
            }
            CHECK(covered == layers);
        }
    }
}

// AMD drivers sample uneven block mips wrong, so a 1365x1365 array is encoded at 1536x1536 from a
// decode at the guest's size. Neither the batches nor a last one with fewer layers may change it.
TEST_CASE("ASTC to BCn: a 1365 array encoded at 1536 is the same with a short last batch",
          "[astc_bcn_batches]") {
    TestDevice test;
    Transcoder transcoder(*test.device);

    const auto make_info = [](u32 size, s32 levels, s32 layers) {
        VideoCommon::ImageInfo info;
        info.format = VideoCore::Surface::PixelFormat::ASTC_2D_4X4_UNORM;
        info.type = VideoCommon::ImageType::e2D;
        info.size = {size, size, 1};
        info.block = {0, 4, 0};
        info.resources.levels = levels;
        info.resources.layers = layers;
        info.layer_stride = VideoCommon::CalculateLayerStride(info);
        info.maybe_unaligned_layer_stride = VideoCommon::CalculateLayerSize(info);
        return info;
    };
    constexpr u32 Layers = 3;
    const VideoCommon::ImageInfo info = make_info(1365, 11, Layers);
    const VideoCommon::ImageInfo host = make_info(1536, 8, Layers);
    const std::vector<u8> guest = GuestAstc(VideoCommon::CalculateGuestSizeInBytes(info));

    // One colour a layer: resampling keeps it, unless texels past the guest's size get in.
    constexpr std::array<u8, Layers> reds{40, 120, 220};
    std::vector<u8> solid(guest.size());
    for (size_t i = 0; i < solid.size(); ++i) {
        constexpr std::array<u8, 8> void_extent{0xFC, 0xFD, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF};
        const size_t byte = i % 16;
        const size_t layer = (std::min)(i / info.layer_stride, size_t{Layers - 1});
        solid[i] = byte < 8 ? void_extent[byte] : byte < 10 ? reds[layer] : 0xFF;
    }
    // As the texture cache's: larger than the guest's size, and holding another texture.
    const Transcoder::Decode scratch = transcoder.MakeDecode(1536, 1536, 11, 2);
    const VideoCommon::ImageInfo larger = make_info(1536, 11, 2);
    const std::vector<u8> larger_guest = GuestAstc(VideoCommon::CalculateGuestSizeInBytes(larger));
    bool scratch_used = false;

    for (const bool bc3 : {false, true}) {
        INFO("bc3 " << bc3);
        const std::vector<u8> whole = transcoder.Run(info, guest, Layers, bc3, 0xCD, &host);
        // Different fills: a byte the encoder skipped differs between the two runs.
        CHECK(transcoder.Run(info, guest, Layers, bc3, 0x5A, &host) == whole);
        CHECK(transcoder.Run(info, guest, 2, bc3, 0x5A, &host) == whole);
        CHECK(transcoder.Run(info, guest, 1, bc3, 0x5A, &host) == whole);

        auto recorded_larger = transcoder.RecordIn(larger, larger_guest, *scratch.image,
                                                   scratch.views, 2, bc3, 0x5A, scratch_used);
        scratch_used = true;
        auto recorded = transcoder.RecordIn(info, guest, *scratch.image, scratch.views, 2, bc3,
                                            0x5A, true, &host);
        auto recorded_solid = transcoder.RecordIn(info, solid, *scratch.image, scratch.views, 2,
                                                  bc3, 0x5A, true, &host);
        transcoder.scheduler.Finish();
        static_cast<void>(transcoder.Read(recorded_larger));
        CHECK(transcoder.Read(recorded) == whole);

        const size_t block_bytes = bc3 ? 16 : 8;
        const Vulkan::BcBlockPlan plan = recorded_solid.whole;
        const std::vector<u8> blocks = transcoder.Read(recorded_solid);
        REQUIRE(plan.level_offsets.size() == 8);
        for (size_t level = 0; level < plan.level_offsets.size(); ++level) {
            const u32 side = Common::DivCeil(1536U >> level, 4U);
            REQUIRE(plan.layer_bytes[level] == side * side * block_bytes);
            for (u32 layer = 0; layer < Layers; ++layer) {
                CAPTURE(level, layer);
                const u8* const first =
                    blocks.data() + plan.level_offsets[level] + layer * plan.layer_bytes[level];
                // The first colour endpoint, RGB565.
                u16 endpoint;
                std::memcpy(&endpoint, first + block_bytes - 8, sizeof(endpoint));
                const int red = (endpoint >> 11) * 255 / 31;
                CHECK(std::abs(red - int{reds[layer]}) <= 8);
                bool same = true;
                for (u64 at = 0; at < plan.layer_bytes[level]; at += block_bytes) {
                    same &= std::memcmp(first, first + at, block_bytes) == 0;
                }
                CHECK(same);
            }
        }
    }
}
