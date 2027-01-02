// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <chrono>

#include "common/logging.h"
#include "video_core/renderer_vulkan/pipeline_updates.h"
#include "video_core/renderer_vulkan/vk_scheduler.h"
#include "video_core/shader_jobs.h"

namespace Vulkan {
namespace {
/// How long a late frame holds the compiles back. Long enough that frames between two late ones in
/// a heavy scene start none.
constexpr std::chrono::seconds UpdateHold{1};
} // Anonymous namespace

PipelineUpdates::PipelineUpdates(VideoCommon::ShaderJobScheduler& jobs_, std::filesystem::path file,
                                 const VideoCommon::ShaderCacheV2::DeviceIdentity& identity,
                                 u64 settings, bool saves_driver_cache_)
    : jobs{jobs_}, shaders{std::move(file), identity, settings},
      saves_driver_cache{saves_driver_cache_} {}

void PipelineUpdates::Replaced(const VideoCommon::ShaderCacheV2::FinishedKey& key,
                               std::span<const VideoCommon::ShaderCacheV2::FinishedStage> stages,
                               vk::Pipeline older) {
    {
        std::scoped_lock lock{mutex};
        replaced.push_back(std::move(older));
    }
    shaders.StoreReplacement(key, stages, saves_driver_cache);
}

size_t PipelineUpdates::TickFrame(Scheduler& scheduler) {
    const auto now = std::chrono::steady_clock::now();
    if (frame_room.Late(now) && shaders.GetCounts().Left() != 0) {
        jobs.HoldUpdates(now + UpdateHold);
    }
    while (!retired.empty() && scheduler.IsFree(retired.front().first)) {
        retired.pop_front();
    }
    std::vector<vk::Pipeline> taken;
    {
        std::scoped_lock lock{mutex};
        taken.swap(replaced);
    }
    const size_t count = taken.size();
    if (count == 0) {
        return 0;
    }
    retired.emplace_back(scheduler.CurrentTick(), std::move(taken));
    if (const auto counts = shaders.GetCounts(); counts.Left() == 0 && !reported) {
        reported = true;
        LOG_INFO(Render_Vulkan,
                 "All {} pipelines that started with an earlier build's shaders have this build's "
                 "now ({} refused by the driver)",
                 counts.replaced, counts.refused);
    }
    return count;
}

} // namespace Vulkan
