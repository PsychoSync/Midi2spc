#include "midi2spc/VoiceAllocator.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <set>

TEST_CASE("VoiceAllocator caps a 12-voice piano passage at eight voices",
          "[voice][allocation][polyphony]") {
    midi2spc::SongIR song;
    song.duration_ticks = 480;
    song.tracks.push_back({0, "Piano", {}, 100});

    for (int pitch = 48; pitch < 60; ++pitch) {
        song.tracks[0].notes.push_back({
            0,
            480,
            pitch,
            96,
            pitch % 16
        });
    }

    midi2spc::OptimizerConfig config;
    config.voicePriorityMode =
        midi2spc::VoicePriorityMode::MelodyHighest;
    config.enableSmartVoiceStealing = true;
    config.dropInnerChordTonesFirst = true;
    config.sustainTailTruncationThreshold = 6;

    midi2spc::VoiceAllocator allocator(config);
    midi2spc::VoiceAllocationResult result =
        allocator.allocate(song);

    REQUIRE(result.originalPeakPolyphony == 12);
    REQUIRE(result.original_peak_polyphony == 12);
    REQUIRE(result.compactedPeakPolyphony == 8);
    REQUIRE(result.compacted_peak_polyphony == 8);
    REQUIRE(result.totalVoiceSteals >= 4);
    REQUIRE(result.total_voice_steals ==
            result.totalVoiceSteals);
    REQUIRE(result.allocations.size() == 12);
    REQUIRE(result.allocatedNoteCount == 12);
    REQUIRE(result.inputNoteCount == 12);
    REQUIRE(result.droppedNoteCount == 0);
    REQUIRE(result.truncatedNoteCount >= 4);

    std::set<int> channels;
    for (const midi2spc::AllocatedVoice& allocation :
         result.allocations) {
        REQUIRE(allocation.channel >= 0);
        REQUIRE(allocation.channel <= 7);
        channels.insert(allocation.channel);
    }
    REQUIRE(channels.size() <= 8);

    std::size_t allocatedNotes = 0;
    for (const midi2spc::Track& track : result.song.tracks) {
        allocatedNotes += track.notes.size();
        for (const midi2spc::Note& note : track.notes) {
            REQUIRE(note.channel >= 0);
            REQUIRE(note.channel <= 7);
        }
    }
    REQUIRE(allocatedNotes == 12);
}

TEST_CASE("VoiceAllocator smart stealing can be disabled",
          "[voice][allocation][stealing]") {
    midi2spc::SongIR song;
    song.duration_ticks = 100;
    song.tracks.push_back({0, "Piano", {}});

    for (int pitch = 60; pitch < 72; ++pitch) {
        song.tracks[0].notes.push_back({
            0, 100, pitch, 100, 0
        });
    }

    midi2spc::OptimizerConfig config;
    config.enableSmartVoiceStealing = false;

    midi2spc::VoiceAllocationResult result =
        midi2spc::VoiceAllocator(config).allocate(song);

    REQUIRE(result.compactedPeakPolyphony == 8);
    REQUIRE(result.totalVoiceSteals == 0);
}

TEST_CASE(
    "VoiceAllocator distributes sequential notes across all voices",
    "[voice][allocation][distribution]"
) {
    midi2spc::SongIR song;
    song.duration_ticks = 800;
    song.tracks.push_back({
        0,
        "Sustain Lead",
        {}
    });
    for (int index = 0; index < 8; ++index) {
        song.tracks[0].notes.push_back({
            index * 100,
            40,
            60 + index,
            100,
            0
        });
    }

    midi2spc::OptimizerConfig config;
    config.useAllAvailableVoices = true;
    config.enableSmartVoiceStealing = true;
    const midi2spc::VoiceAllocationResult result =
        midi2spc::VoiceAllocator(config).allocate(
            song
        );

    std::set<int> channels;
    for (const midi2spc::AllocatedVoice& allocation :
         result.allocations) {
        channels.insert(allocation.channel);
    }
    REQUIRE(result.allocations.size() == 8);
    REQUIRE(channels.size() == 8);
}

TEST_CASE("Voice steals take a released sustain tail before a held note",
          "[voice][allocation][sustain]") {
    midi2spc::SongIR song;
    song.duration_ticks = 1000;
    song.tracks.push_back({0, "Piano", {}, 100});
    // Seven notes held through the pedal, then one released early by its key.
    for (int pitch = 60; pitch < 67; ++pitch) {
        song.tracks[0].notes.push_back({0, 500, pitch, 96, 0});
    }
    song.tracks[0].notes.push_back({50, 50, 72, 96, 0});
    // A ninth note arrives while all eight voices are in use.
    song.tracks[0].notes.push_back({200, 300, 74, 96, 0});
    song.sustain_spans.push_back({0, 0, 0, 1000});

    midi2spc::OptimizerConfig config;
    config.useAllAvailableVoices = true;
    config.enableSmartVoiceStealing = true;
    config.dropInnerChordTonesFirst = true;

    midi2spc::VoiceAllocator allocator(config);
    const midi2spc::VoiceAllocationResult result =
        allocator.allocate(song);

    REQUIRE(result.totalVoiceSteals == 1);
    REQUIRE(result.soundingNoteCutCount == 0);
    REQUIRE(result.droppedNoteCount == 0);
    const auto released = std::find_if(
        result.allocations.begin(),
        result.allocations.end(),
        [](const midi2spc::AllocatedVoice& voice) {
            return voice.pitch == 72;
        }
    );
    REQUIRE(released != result.allocations.end());
    REQUIRE(released->durationTicks == 150);
}
