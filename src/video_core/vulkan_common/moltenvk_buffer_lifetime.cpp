// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <deque>
#include <mutex>
#include <unordered_set>
#include <utility>
#include <vector>

#include <dlfcn.h>
#include <objc/message.h>
#include <objc/runtime.h>

#include "common/logging.h"
#include "video_core/vulkan_common/moltenvk_buffer_lifetime.h"

namespace Vulkan {
namespace {

using GetMetalBuffer = void(VKAPI_PTR*)(VkBuffer buffer, id* metal_buffer);

struct Batch {
    VkFence fence{};
    std::vector<id> buffers;
};

struct State {
    PFN_vkCreateBuffer create_buffer{};
    PFN_vkDestroyBuffer destroy_buffer{};
    PFN_vkQueueSubmit queue_submit{};
    PFN_vkQueueSubmit2 queue_submit2{};
    PFN_vkCreateFence create_fence{};
    PFN_vkDestroyFence destroy_fence{};
    PFN_vkGetFenceStatus get_fence_status{};
    PFN_vkResetFences reset_fences{};
    GetMetalBuffer get_metal_buffer{};

    std::mutex mutex;
    VkDevice device{};
    std::unordered_set<VkBuffer> addressable;
    std::vector<id> destroyed;
    std::deque<Batch> batches;
    std::vector<VkFence> spare_fences;
};

State state;

void Send(id object, const char* selector) {
    reinterpret_cast<void (*)(id, SEL)>(objc_msgSend)(object, sel_registerName(selector));
}

void Release(const std::vector<id>& buffers) {
    for (const id buffer : buffers) {
        Send(buffer, "release");
    }
}

VKAPI_ATTR VkResult VKAPI_CALL CreateBuffer(VkDevice device, const VkBufferCreateInfo* create_info,
                                            const VkAllocationCallbacks* allocator,
                                            VkBuffer* buffer) {
    const VkResult result = state.create_buffer(device, create_info, allocator, buffer);
    if (result == VK_SUCCESS &&
        (create_info->usage & VK_BUFFER_USAGE_SHADER_DEVICE_ADDRESS_BIT) != 0) {
        std::scoped_lock lock{state.mutex};
        state.device = device;
        state.addressable.insert(*buffer);
    }
    return result;
}

VKAPI_ATTR void VKAPI_CALL DestroyBuffer(VkDevice device, VkBuffer buffer,
                                         const VkAllocationCallbacks* allocator) {
    bool addressable{};
    if (buffer != VK_NULL_HANDLE) {
        std::scoped_lock lock{state.mutex};
        addressable = state.addressable.erase(buffer) != 0;
    }
    id metal_buffer{};
    if (addressable) {
        state.get_metal_buffer(buffer, &metal_buffer);
        if (metal_buffer != nullptr) {
            Send(metal_buffer, "retain");
        }
    }
    state.destroy_buffer(device, buffer, allocator);
    // MoltenVK passes the buffer to every submission until here, so only a later fence covers it.
    if (metal_buffer != nullptr) {
        std::scoped_lock lock{state.mutex};
        state.destroyed.push_back(metal_buffer);
    }
}

/// A submission that was being encoded when a buffer was destroyed is covered too, because the
/// fence goes in after it.
void FenceDestroyedBuffers(VkQueue queue) {
    std::vector<Batch> done;
    {
        std::scoped_lock lock{state.mutex};
        while (!state.batches.empty() &&
               state.get_fence_status(state.device, state.batches.front().fence) != VK_NOT_READY) {
            done.push_back(std::move(state.batches.front()));
            state.batches.pop_front();
            state.spare_fences.push_back(done.back().fence);
        }
        if (!state.destroyed.empty()) {
            VkFence fence{};
            if (!state.spare_fences.empty()) {
                fence = state.spare_fences.back();
                state.spare_fences.pop_back();
                state.reset_fences(state.device, 1, &fence);
            } else {
                const VkFenceCreateInfo fence_ci{
                    .sType = VK_STRUCTURE_TYPE_FENCE_CREATE_INFO,
                    .pNext = nullptr,
                    .flags = 0,
                };
                state.create_fence(state.device, &fence_ci, nullptr, &fence);
            }
            if (fence != VK_NULL_HANDLE) {
                if (state.queue_submit(queue, 0, nullptr, fence) == VK_SUCCESS) {
                    state.batches.push_back({fence, std::exchange(state.destroyed, {})});
                } else {
                    state.destroy_fence(state.device, fence, nullptr);
                }
            }
        }
    }
    for (const Batch& batch : done) {
        Release(batch.buffers);
    }
}

VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit(VkQueue queue, u32 count, const VkSubmitInfo* submits,
                                           VkFence fence) {
    const VkResult result = state.queue_submit(queue, count, submits, fence);
    FenceDestroyedBuffers(queue);
    return result;
}

VKAPI_ATTR VkResult VKAPI_CALL QueueSubmit2(VkQueue queue, u32 count, const VkSubmitInfo2* submits,
                                            VkFence fence) {
    const VkResult result = state.queue_submit2(queue, count, submits, fence);
    FenceDestroyedBuffers(queue);
    return result;
}

} // Anonymous namespace

void KeepAddressableMetalBuffers(vk::DeviceDispatch& dld) {
    Dl_info library{};
    if (dladdr(reinterpret_cast<const void*>(dld.vkDestroyBuffer), &library) != 0) {
        if (void* const handle = dlopen(library.dli_fname, RTLD_LAZY | RTLD_NOLOAD)) {
            state.get_metal_buffer =
                reinterpret_cast<GetMetalBuffer>(dlsym(handle, "vkGetMTLBufferMVK"));
            dlclose(handle);
        }
    }
    if (state.get_metal_buffer == nullptr) {
        LOG_WARNING(Render_Vulkan, "MoltenVK has no vkGetMTLBufferMVK: destroying a buffer shaders "
                                   "read by address can crash");
        return;
    }
    state.create_buffer = std::exchange(dld.vkCreateBuffer, CreateBuffer);
    state.destroy_buffer = std::exchange(dld.vkDestroyBuffer, DestroyBuffer);
    state.queue_submit = std::exchange(dld.vkQueueSubmit, QueueSubmit);
    if (dld.vkQueueSubmit2 != nullptr) {
        state.queue_submit2 = std::exchange(dld.vkQueueSubmit2, QueueSubmit2);
    }
    state.create_fence = dld.vkCreateFence;
    state.destroy_fence = dld.vkDestroyFence;
    state.get_fence_status = dld.vkGetFenceStatus;
    state.reset_fences = dld.vkResetFences;
}

void ReleaseKeptMetalBuffers(VkDevice device) {
    std::scoped_lock lock{state.mutex};
    if (state.device != device) {
        return;
    }
    for (const Batch& batch : state.batches) {
        Release(batch.buffers);
        state.destroy_fence(device, batch.fence, nullptr);
    }
    state.batches.clear();
    Release(state.destroyed);
    state.destroyed.clear();
    for (const VkFence fence : state.spare_fences) {
        state.destroy_fence(device, fence, nullptr);
    }
    state.spare_fences.clear();
    state.addressable.clear();
    state.device = VK_NULL_HANDLE;
}

} // namespace Vulkan
