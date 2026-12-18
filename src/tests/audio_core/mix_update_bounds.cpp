// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/common/common.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/behavior/info_updater.h"
#include "audio_core/renderer/effect/effect_context.h"
#include "audio_core/renderer/mix/mix_context.h"
#include "audio_core/renderer/mix/mix_info.h"
#include "audio_core/renderer/splitter/splitter_context.h"
#include "common/common_types.h"

namespace {

using AudioCore::Renderer::BehaviorInfo;
using AudioCore::Renderer::EffectContext;
using AudioCore::Renderer::InfoUpdater;
using AudioCore::Renderer::MixContext;
using AudioCore::Renderer::MixInfo;
using AudioCore::Renderer::SplitterContext;

constexpr s32 MixCount{2};
constexpr u32 DirtyHeaderSize{sizeof(MixInfo::InDirtyParameter)};
constexpr u32 RecordSize{sizeof(MixInfo::InParameter)};

struct MixUpdateFixture {
    MixUpdateFixture() {
        behaviour.SetUserLibRevision(7);
        mix_context.Initialize(sorted, infos, MixCount, effect_order, 0, node_states,
                               node_states.size(), edge_matrix, edge_matrix.size());
    }

    // Build an input buffer holding one dirty mix update with a single record whose
    // mix_id is the given value, then run the mixes section over it.
    Result RunMixUpdate(s32 record_mix_id) {
        std::vector<u8> input(0x40 + DirtyHeaderSize + RecordSize, 0);
        std::vector<u8> output(0x40, 0);

        // UpdateDataHeader is private to InfoUpdater; lay out the 0x40-byte header by offset.
        // 0x00 revision, 0x18 mix section size, 0x3C total header size.
        const auto write_u32{[&input](const u64 offset, const u32 value) {
            std::memcpy(input.data() + offset, &value, sizeof(value));
        }};
        write_u32(0x00, 7);
        write_u32(0x18, DirtyHeaderSize + RecordSize);
        write_u32(0x3C, 0x40);

        auto* dirty{reinterpret_cast<MixInfo::InDirtyParameter*>(input.data() + 0x40)};
        dirty->count = 1;

        auto* record{reinterpret_cast<MixInfo::InParameter*>(input.data() + 0x40 +
                                                             DirtyHeaderSize)};
        record->in_use = false;
        record->mix_id = record_mix_id;

        InfoUpdater updater{input, output, nullptr, behaviour};
        return updater.UpdateMixes(mix_context, 1, effect_context, splitter_context);
    }

    BehaviorInfo behaviour{};
    std::array<s32, 4> effect_order{};
    std::array<MixInfo, MixCount> infos{MixInfo{effect_order, 0, behaviour},
                                        MixInfo{effect_order, 0, behaviour}};
    std::array<MixInfo*, MixCount> sorted{&infos[0], &infos[1]};
    std::array<u8, 16> node_states{};
    std::array<u8, 16> edge_matrix{};
    MixContext mix_context{};
    EffectContext effect_context{};
    SplitterContext splitter_context{};
};

} // namespace

TEST_CASE("Dirty mix updates reject out-of-range mix ids", "[audio][renderer][mix]") {
    MixUpdateFixture fixture;

    // One past the end of the context's mix array.
    REQUIRE(fixture.RunMixUpdate(MixCount) == Service::Audio::ResultInvalidUpdateInfo);
    // The unused sentinel is not a valid mix to update either.
    REQUIRE(fixture.RunMixUpdate(AudioCore::UnusedMixId) ==
            Service::Audio::ResultInvalidUpdateInfo);
    // Negative ids index before the array.
    REQUIRE(fixture.RunMixUpdate(-1) == Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Dirty mix updates accept in-range mix ids", "[audio][renderer][mix]") {
    MixUpdateFixture fixture;

    REQUIRE(fixture.RunMixUpdate(0).IsSuccess());
    REQUIRE(fixture.RunMixUpdate(MixCount - 1).IsSuccess());
}
