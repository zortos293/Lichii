// SPDX-FileCopyrightText: Copyright 2026 Eden Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <vector>
#include <catch2/catch_test_macros.hpp>

#include "audio_core/common/audio_renderer_parameter.h"
#include "audio_core/common/common.h"
#include "audio_core/common/workbuffer_allocator.h"
#include "audio_core/renderer/behavior/behavior_info.h"
#include "audio_core/renderer/splitter/splitter_context.h"

// SplitterContext::Update parses a guest update blob. The header counts and every record
// offset must stay inside the blob; a truncated blob must fail instead of reading past it.

namespace {
// Layout of the guest parameter header (private inside SplitterContext).
struct InParameterHeader {
    u32 magic;
    s32 info_count;
    s32 destination_count;
    char unk0C[0x14];
};
static_assert(sizeof(InParameterHeader) == 0x20);

AudioCore::Renderer::SplitterContext MakeContext(AudioCore::WorkbufferAllocator& allocator) {
    AudioCore::Renderer::BehaviorInfo behavior{};
    behavior.SetUserLibRevision(2);
    AudioCore::AudioRendererParameterInternal params{};
    params.splitter_infos = 2;
    params.splitter_destinations = 2;
    AudioCore::Renderer::SplitterContext context{};
    REQUIRE(context.Initialize(behavior, params, allocator));
    return context;
}
} // namespace

TEST_CASE("Audio renderer splitter update rejects truncated blobs", "[audio_core]") {
    std::vector<u8> workbuffer(0x1000, 0);
    AudioCore::WorkbufferAllocator allocator{workbuffer, workbuffer.size()};
    auto context{MakeContext(allocator)};

    // Smaller than the parameter header.
    std::vector<u8> blob(sizeof(InParameterHeader) - 1, 0);
    REQUIRE_FALSE(context.Update(blob.data(), blob.size()));

    // Valid header, one destination announced, but no room for its record.
    blob.resize(sizeof(InParameterHeader));
    auto* header = reinterpret_cast<InParameterHeader*>(blob.data());
    header->magic = AudioCore::GetSplitterInParamHeaderMagic();
    header->info_count = 0;
    header->destination_count = 1;
    REQUIRE_FALSE(context.Update(blob.data(), blob.size()));

    // Header counts beyond the initialized limits.
    header->destination_count = 3;
    REQUIRE_FALSE(context.Update(blob.data(), blob.size()));
    header->destination_count = -1;
    REQUIRE_FALSE(context.Update(blob.data(), blob.size()));
}
