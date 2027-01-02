// SPDX-FileCopyrightText: Copyright 2027 Lichii Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include "video_core/vulkan_common/vulkan_wrapper.h"

namespace Vulkan {

/// MoltenVK hands Metal every buffer that has a device address with each pipeline that reads
/// memory by address, and doesn't keep those buffers alive. Destroying one that no pending work
/// uses, which Vulkan allows, can then crash the thread that submits or lose the device
/// (KhronosGroup/MoltenVK#2876). This replaces the buffer and submit functions of dld with ones
/// that keep the Metal buffer of a destroyed buffer until the work submitted by then is done.
void KeepAddressableMetalBuffers(vk::DeviceDispatch& dld);

/// Releases what is still kept. The device has to be idle.
void ReleaseKeptMetalBuffers(VkDevice device);

} // namespace Vulkan
