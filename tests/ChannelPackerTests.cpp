#include "midi2spc/ChannelPacker.h"
#include "midi2spc/VoiceAllocator.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <set>

TEST_CASE("ChannelPacker hockets interleaved monophonic tracks",
          "[channel][hocket]") {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 220;
    song.tempo_events.push_back({0, 120.0});
    song.tracks = {
        {0, "Bass", {{0, 20, 36, 100, 0}}},
        {1, "Snare", {{60, 20, 48, 110, 1}}},
        {2, "Hi-Hat", {{120, 20, 72, 80, 2}}},
        {3, "Arpeggio", {{180, 20, 60, 90, 3}}}
    };

    midi2spc::OptimizerConfig config;
    config.enableHocketChannelPacking = true;
    config.minHocketGapMs = 15;

    midi2spc::ChannelPackingResult result =
        midi2spc::ChannelPacker(config).pack(song);

    REQUIRE(result.originalChannelCount == 4);
    REQUIRE(result.packedChannelCount == 1);
    REQUIRE(result.channelsFreed == 3);

    std::set<int> srcns;
    for (const midi2spc::Track& track : result.song.tracks) {
        REQUIRE(track.notes.size() == 1);
        REQUIRE(track.notes.front().channel == 0);
        srcns.insert(track.notes.front().srcn);
    }
    REQUIRE(srcns.size() == 4);
}

TEST_CASE("ChannelPacker preserves the configured release gap",
          "[channel][hocket][gap]") {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 130;
    song.tempo_events.push_back({0, 120.0});
    song.tracks = {
        {0, "Bass", {{0, 100, 36, 100, 0}}},
        {1, "Snare", {{110, 10, 48, 110, 1}}}
    };

    midi2spc::OptimizerConfig config;
    config.enableHocketChannelPacking = true;
    config.minHocketGapMs = 15;

    midi2spc::ChannelPackingResult result =
        midi2spc::ChannelPacker(config).pack(song);

    REQUIRE(result.originalChannelCount == 2);
    REQUIRE(result.packedChannelCount == 2);
    REQUIRE(result.channelsFreed == 0);
}

TEST_CASE(
    "Hocket routing preserves original MIDI sustain channels",
    "[channel][hocket][fidelity]"
) {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 300;
    song.tracks.push_back({
        0,
        "Lead",
        {{0, 10, 60, 100, 0}}
    });
    song.tracks.push_back({
        1,
        "Pad",
        {{100, 10, 64, 100, 1}}
    });
    song.tracks[0].notes[0]
        .source_midi_channel = 0;
    song.tracks[1].notes[0]
        .source_midi_channel = 1;
    song.sustain_spans.push_back({
        1,
        1,
        100,
        300
    });

    midi2spc::OptimizerConfig config;
    config.enableHocketChannelPacking = true;
    config.minHocketGapMs = 15;
    config.enableDynamicVoiceAllocation = false;
    const midi2spc::ChannelPackingResult packed =
        midi2spc::ChannelPacker(config).pack(song);
    REQUIRE(
        packed.song.tracks[1].notes[0].channel ==
        packed.song.tracks[0].notes[0].channel
    );
    REQUIRE(
        packed.song.tracks[1].notes[0]
            .source_midi_channel == 1
    );

    const midi2spc::VoiceAllocationResult allocated =
        midi2spc::VoiceAllocator(config)
            .allocate(packed.song);
    const auto found =
        std::find_if(
            allocated.allocations.begin(),
            allocated.allocations.end(),
            [](const midi2spc::AllocatedVoice&
                   voice) {
                return voice.trackIndex == 1;
            }
        );
    REQUIRE(
        found != allocated.allocations.end()
    );
    REQUIRE(found->sourceMidiChannel == 1);
    REQUIRE(found->durationTicks == 200);
}
