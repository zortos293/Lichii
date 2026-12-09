// SPDX-License-Identifier: GPL-2.0-or-later

#include <array>
#include <cstring>
#include <vector>

#include <catch2/catch_test_macros.hpp>

#include "audio_core/common/audio_renderer_parameter.h"
#include "audio_core/common/common.h"
#include "audio_core/common/workbuffer_allocator.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/behavior/info_updater.h"
#include "audio_core/renderer/effect/effect_context.h"
#include "audio_core/renderer/mix/mix_context.h"
#include "audio_core/renderer/mix/mix_info.h"
#include "audio_core/renderer/nodes/edge_matrix.h"
#include "audio_core/renderer/nodes/node_states.h"
#include "audio_core/renderer/splitter/splitter_context.h"
#include "audio_core/renderer/splitter/splitter_destinations_data.h"
#include "audio_core/renderer/splitter/splitter_info.h"
#include "common/common_types.h"

namespace {

using AudioCore::AudioRendererParameterInternal;
using AudioCore::WorkbufferAllocator;
using AudioCore::Renderer::BehaviorInfo;
using AudioCore::Renderer::EdgeMatrix;
using AudioCore::Renderer::EffectContext;
using AudioCore::Renderer::InfoUpdater;
using AudioCore::Renderer::MixContext;
using AudioCore::Renderer::MixInfo;
using AudioCore::Renderer::NodeStates;
using AudioCore::Renderer::SplitterContext;
using AudioCore::Renderer::SplitterDestinationData;
using AudioCore::Renderer::SplitterInfo;

constexpr s32 MixCount{2};
constexpr u64 UpdateHeaderSize{0x40};
constexpr u64 SplitterHeaderSize{0x20};
constexpr u64 InfoRecordSize{sizeof(SplitterInfo::InParameter)};
constexpr u64 DestIdListSize{4 * sizeof(s32)};
constexpr u64 DataRecordSize{sizeof(SplitterDestinationData::InParameter)};

struct SplitterDestMixFixture {
    SplitterDestMixFixture() {
        // Revision 7: splitter supported and bug-fixed, pre-biquad record format.
        behaviour.SetUserLibRevision(7);
        mix_context.Initialize(sorted, infos, MixCount, effect_order, 0, node_states,
                               node_states.size(), edge_matrix, edge_matrix.size());
        AudioRendererParameterInternal params{};
        params.splitter_infos = 1;
        params.splitter_destinations = 1;
        splitter_context.Initialize(behaviour, params, allocator);
    }

    // Configure splitter 0's destination 0 with the given destination mix id.
    Result ConfigureDestination(const s32 dest_mix_id) {
        std::vector<u8> input(UpdateHeaderSize + SplitterHeaderSize + InfoRecordSize +
                                  DestIdListSize + DataRecordSize,
                              0);
        std::vector<u8> output(UpdateHeaderSize, 0);

        const auto write_u32{[&input](const u64 offset, const u32 value) {
            std::memcpy(input.data() + offset, &value, sizeof(value));
        }};
        write_u32(0x00, 7);
        write_u32(0x24, static_cast<u32>(input.size() - UpdateHeaderSize));
        write_u32(0x3C, UpdateHeaderSize);

        u8* section{input.data() + UpdateHeaderSize};
        const u32 header_magic{AudioCore::GetSplitterInParamHeaderMagic()};
        std::memcpy(section + 0x00, &header_magic, sizeof(header_magic));
        const s32 one{1};
        std::memcpy(section + 0x04, &one, sizeof(one));  // info_count
        std::memcpy(section + 0x08, &one, sizeof(one));  // destination_count

        auto* info{reinterpret_cast<SplitterInfo::InParameter*>(section + SplitterHeaderSize)};
        info->magic = AudioCore::GetSplitterInfoMagic();
        info->id = 0;
        info->sample_rate = 48000;
        info->destination_count = 1;

        const u32 dest_id{0};
        std::memcpy(section + SplitterHeaderSize + InfoRecordSize, &dest_id, sizeof(dest_id));

        auto* record{reinterpret_cast<SplitterDestinationData::InParameter*>(
            section + SplitterHeaderSize + InfoRecordSize + DestIdListSize)};
        record->magic = AudioCore::GetSplitterSendDataMagic();
        record->id = 0;
        record->mix_volumes.fill(1.0f);
        record->mix_id = dest_mix_id;
        record->in_use = true;

        InfoUpdater updater{input, output, nullptr, behaviour};
        return updater.UpdateSplitterInfo(splitter_context);
    }

    // Connect mix 0 to splitter 0; mix 1 stays unconnected.
    Result RunMixUpdate() {
        constexpr u64 dirty_size{sizeof(MixInfo::InDirtyParameter)};
        constexpr u64 record_size{sizeof(MixInfo::InParameter)};
        std::vector<u8> input(UpdateHeaderSize + dirty_size + MixCount * record_size, 0);
        std::vector<u8> output(UpdateHeaderSize, 0);

        const auto write_u32{[&input](const u64 offset, const u32 value) {
            std::memcpy(input.data() + offset, &value, sizeof(value));
        }};
        write_u32(0x00, 7);
        write_u32(0x18, static_cast<u32>(dirty_size + MixCount * record_size));
        write_u32(0x3C, UpdateHeaderSize);

        auto* dirty{reinterpret_cast<MixInfo::InDirtyParameter*>(input.data() + UpdateHeaderSize)};
        dirty->count = MixCount;

        for (s32 i = 0; i < MixCount; i++) {
            auto* record{reinterpret_cast<MixInfo::InParameter*>(
                input.data() + UpdateHeaderSize + dirty_size + i * record_size)};
            record->in_use = true;
            record->buffer_count = 0;
            record->mix_id = i;
            record->dest_mix_id = AudioCore::UnusedMixId;
            record->dest_splitter_id = i == 0 ? 0 : AudioCore::UnusedSplitterId;
        }

        InfoUpdater updater{input, output, nullptr, behaviour};
        return updater.UpdateMixes(mix_context, 1, effect_context, splitter_context);
    }

    bool AnyEdgeFromMix0() {
        auto& matrix{mix_context.GetEdgeMatrix()};
        for (u32 i = 0; i < matrix.GetNodeCount(); i++) {
            if (matrix.Connected(0, i)) {
                return true;
            }
        }
        return false;
    }

    BehaviorInfo behaviour{};
    std::array<s32, 4> effect_order{};
    std::array<MixInfo, MixCount> infos{MixInfo{effect_order, 0, behaviour},
                                        MixInfo{effect_order, 0, behaviour}};
    std::array<MixInfo*, MixCount> sorted{&infos[0], &infos[1]};
    std::array<u8, 0x400> node_states{};
    std::array<u8, 0x400> edge_matrix{};
    MixContext mix_context{};
    EffectContext effect_context{};
    std::array<u8, 0x2000> workbuffer{};
    WorkbufferAllocator allocator{workbuffer, workbuffer.size()};
    SplitterContext splitter_context{};
};

TEST_CASE("Splitter destination with a valid mix id connects", "[audio_core]") {
    SplitterDestMixFixture fixture{};
    REQUIRE(fixture.ConfigureDestination(1).IsSuccess());
    REQUIRE(fixture.RunMixUpdate().IsSuccess());
    REQUIRE(fixture.mix_context.GetEdgeMatrix().Connected(0, 1));
}

TEST_CASE("Splitter destination with the unused mix id connects nowhere", "[audio_core]") {
    SplitterDestMixFixture fixture{};
    REQUIRE(fixture.ConfigureDestination(AudioCore::UnusedMixId).IsSuccess());
    REQUIRE(fixture.RunMixUpdate().IsSuccess());
    REQUIRE(!fixture.AnyEdgeFromMix0());
}

TEST_CASE("Splitter destination with an out-of-range mix id connects nowhere", "[audio_core]") {
    SplitterDestMixFixture fixture{};
    REQUIRE(fixture.ConfigureDestination(0x40000000).IsSuccess());
    REQUIRE(fixture.RunMixUpdate().IsSuccess());
    REQUIRE(!fixture.AnyEdgeFromMix0());
}

TEST_CASE("Splitter destination with a negative mix id connects nowhere", "[audio_core]") {
    SplitterDestMixFixture fixture{};
    REQUIRE(fixture.ConfigureDestination(-2).IsSuccess());
    REQUIRE(fixture.RunMixUpdate().IsSuccess());
    REQUIRE(!fixture.AnyEdgeFromMix0());
}

} // namespace
