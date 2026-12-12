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
#include "audio_core/renderer/splitter/splitter_context.h"
#include "common/common_types.h"

namespace {

using AudioCore::AudioRendererParameterInternal;
using AudioCore::WorkbufferAllocator;
using AudioCore::Renderer::BehaviorInfo;
using AudioCore::Renderer::EffectContext;
using AudioCore::Renderer::InfoUpdater;
using AudioCore::Renderer::MixContext;
using AudioCore::Renderer::MixInfo;
using AudioCore::Renderer::SplitterContext;

constexpr s32 MixCount{2};
constexpr u32 SplitterCount{2};
constexpr u32 DirtyHeaderSize{sizeof(MixInfo::InDirtyParameter)};
constexpr u32 RecordSize{sizeof(MixInfo::InParameter)};

// A single guest mix update record; only the fields these tests exercise.
struct MixRecord {
    s32 mix_id;
    s32 dest_mix_id;
    s32 dest_splitter_id;
};

struct MixDestFixture {
    explicit MixDestFixture(const u32 revision) {
        behaviour.SetUserLibRevision(revision);
        mix_context.Initialize(sorted, infos, MixCount, effect_order, 0, node_states,
                               node_states.size(), edge_matrix, edge_matrix.size());
        if (behaviour.IsSplitterSupported()) {
            AudioRendererParameterInternal params{};
            params.splitter_infos = SplitterCount;
            params.splitter_destinations = 4;
            splitter_context.Initialize(behaviour, params, allocator);
        }
    }

    static void FillRecord(MixInfo::InParameter& record, const MixRecord& rec) {
        record.in_use = true;
        record.buffer_count = 0;
        record.mix_id = rec.mix_id;
        record.dest_mix_id = rec.dest_mix_id;
        record.dest_splitter_id = rec.dest_splitter_id;
    }

    // Run a non-dirty (full) mix update; every record in the context is present.
    Result RunFullUpdate(const std::array<MixRecord, MixCount>& records) {
        std::vector<u8> input(0x40 + MixCount * RecordSize, 0);
        std::vector<u8> output(0x40, 0);

        const auto write_u32{[&input](const u64 offset, const u32 value) {
            std::memcpy(input.data() + offset, &value, sizeof(value));
        }};
        write_u32(0x00, 7);
        write_u32(0x18, MixCount * RecordSize);
        write_u32(0x3C, 0x40);

        for (s32 i = 0; i < MixCount; i++) {
            auto* record{reinterpret_cast<MixInfo::InParameter*>(input.data() + 0x40 +
                                                                 i * RecordSize)};
            FillRecord(*record, records[i]);
        }

        InfoUpdater updater{input, output, nullptr, behaviour};
        return updater.UpdateMixes(mix_context, 1, effect_context, splitter_context);
    }

    // Run a dirty (revision 7+) mix update carrying a single record.
    Result RunDirtyUpdate(const MixRecord& rec) {
        std::vector<u8> input(0x40 + DirtyHeaderSize + RecordSize, 0);
        std::vector<u8> output(0x40, 0);

        const auto write_u32{[&input](const u64 offset, const u32 value) {
            std::memcpy(input.data() + offset, &value, sizeof(value));
        }};
        write_u32(0x00, 7);
        write_u32(0x18, DirtyHeaderSize + RecordSize);
        write_u32(0x3C, 0x40);

        auto* dirty{reinterpret_cast<MixInfo::InDirtyParameter*>(input.data() + 0x40)};
        dirty->count = 1;
        FillRecord(*reinterpret_cast<MixInfo::InParameter*>(input.data() + 0x40 +
                                                            DirtyHeaderSize),
                   rec);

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
    std::array<u8, 0x2000> workbuffer{};
    WorkbufferAllocator allocator{workbuffer, workbuffer.size()};
    SplitterContext splitter_context{};
};

} // namespace

TEST_CASE("Full mix updates reject an out-of-range stored mix id", "[audio][renderer][mix]") {
    // Revision 1: full (non-dirty) updates, no splitter support. The record's mix_id is
    // stored on the mix and later indexes the mix array in UpdateDistancesFromFinalMix.
    MixDestFixture fixture{1};

    REQUIRE(fixture.RunFullUpdate(
                {MixRecord{0, AudioCore::UnusedMixId, AudioCore::UnusedSplitterId},
                 MixRecord{0x40000000, AudioCore::UnusedMixId,
                                             AudioCore::UnusedSplitterId}}) ==
            Service::Audio::ResultInvalidUpdateInfo);

    // Negative ids index before the array.
    REQUIRE(fixture.RunFullUpdate(
                {MixRecord{0, AudioCore::UnusedMixId, AudioCore::UnusedSplitterId},
                 MixRecord{-1, AudioCore::UnusedMixId,
                                             AudioCore::UnusedSplitterId}}) ==
            Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Mix updates reject an out-of-range destination mix id", "[audio][renderer][mix]") {
    // Revision 2: full updates with splitter support. A record whose mix_id is FinalMixId
    // (0) used to skip the destination check entirely; the stored destination then
    // indexes the edge matrix and the mix array.
    MixDestFixture fixture{2};

    // The final mix's destination is validated like any other.
    REQUIRE(fixture.RunFullUpdate({MixRecord{0, 0x40000000, AudioCore::UnusedSplitterId},
                                   MixRecord{1, AudioCore::UnusedMixId,
                                             AudioCore::UnusedSplitterId}}) ==
            Service::Audio::ResultInvalidUpdateInfo);

    // One past the end of the mix array is out of range too.
    REQUIRE(fixture.RunFullUpdate(
                {MixRecord{0, AudioCore::UnusedMixId, AudioCore::UnusedSplitterId},
                 MixRecord{1, MixCount, AudioCore::UnusedSplitterId}}) ==
            Service::Audio::ResultInvalidUpdateInfo);

    // Negative destinations index before the array.
    REQUIRE(fixture.RunFullUpdate(
                {MixRecord{0, AudioCore::UnusedMixId, AudioCore::UnusedSplitterId},
                 MixRecord{1, -2, AudioCore::UnusedSplitterId}}) ==
            Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Dirty mix updates reject an out-of-range destination mix id",
          "[audio][renderer][mix]") {
    MixDestFixture fixture{7};

    // The dirty path shares the same destination validation.
    REQUIRE(fixture.RunDirtyUpdate(MixRecord{0, MixCount, AudioCore::UnusedSplitterId}) ==
            Service::Audio::ResultInvalidUpdateInfo);
    REQUIRE(fixture.RunDirtyUpdate(MixRecord{1, 0x40000000, AudioCore::UnusedSplitterId}) ==
            Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Mix updates reject an out-of-range destination splitter id",
          "[audio][renderer][mix]") {
    // Revision 2: the destination splitter id indexes the splitter context in
    // MixInfo::UpdateConnection with no bounds check.
    MixDestFixture fixture{2};

    REQUIRE(fixture.RunFullUpdate({MixRecord{0, AudioCore::UnusedMixId, 0x40000000},
                                   MixRecord{1, AudioCore::UnusedMixId,
                                             AudioCore::UnusedSplitterId}}) ==
            Service::Audio::ResultInvalidUpdateInfo);

    REQUIRE(fixture.RunFullUpdate({MixRecord{0, AudioCore::UnusedMixId, -2},
                                   MixRecord{1, AudioCore::UnusedMixId,
                                             AudioCore::UnusedSplitterId}}) ==
            Service::Audio::ResultInvalidUpdateInfo);
}

TEST_CASE("Mix updates accept in-range ids", "[audio][renderer][mix]") {
    {
        MixDestFixture fixture{1};
        // A sub-mix routed to the final mix, and an unused final-mix destination.
        REQUIRE(fixture
                    .RunFullUpdate({MixRecord{0, AudioCore::UnusedMixId,
                                              AudioCore::UnusedSplitterId},
                                    MixRecord{1, 0, AudioCore::UnusedSplitterId}})
                    .IsSuccess());
    }
    {
        MixDestFixture fixture{2};
        // An in-range splitter destination.
        REQUIRE(fixture
                    .RunFullUpdate({MixRecord{0, AudioCore::UnusedMixId, 0},
                                    MixRecord{1, 0, AudioCore::UnusedSplitterId}})
                    .IsSuccess());
    }
    {
        MixDestFixture fixture{7};
        REQUIRE(fixture.RunDirtyUpdate(MixRecord{0, AudioCore::UnusedMixId,
                                                 AudioCore::UnusedSplitterId})
                    .IsSuccess());
        REQUIRE(fixture.RunDirtyUpdate(MixRecord{1, 0, AudioCore::UnusedSplitterId})
                    .IsSuccess());
    }
}
