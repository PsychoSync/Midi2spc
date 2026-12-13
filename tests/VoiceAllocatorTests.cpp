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

namespace {

// A tracker song at 125 BPM, 24 ticks per quarter: 20 ms per tick.
midi2spc::SongIR trackerSongForAllocation(int tracks) {
    midi2spc::SongIR song;
    song.source_format = midi2spc::ir::SourceFormat::It;
    song.ticks_per_quarter_note = 24;
    song.tempo_events.push_back({0, 125.0});
    for (int index = 0; index < tracks; ++index) {
        song.tracks.push_back({index, "Track", {}, 100});
    }
    return song;
}

} // namespace

TEST_CASE("A tracker note takes a quiet channel over one still ringing out",
          "[voice][tracker][tails]") {
    midi2spc::SongIR song = trackerSongForAllocation(1);
    song.duration_ticks = 48;
    song.tracks[0].notes.push_back({0, 24, 60, 100, 0});
    song.tracks[0].notes.push_back({24, 24, 62, 100, 0});

    const midi2spc::VoiceAllocationResult result =
        midi2spc::VoiceAllocator(midi2spc::OptimizerConfig{}).allocate(song);
    const auto first = std::find_if(
        result.allocations.begin(),
        result.allocations.end(),
        [](const midi2spc::AllocatedVoice& voice) { return voice.pitch == 60; }
    );
    const auto second = std::find_if(
        result.allocations.begin(),
        result.allocations.end(),
        [](const midi2spc::AllocatedVoice& voice) { return voice.pitch == 62; }
    );
    REQUIRE(first != result.allocations.end());
    REQUIRE(second != result.allocations.end());
    // The first note is still releasing, so the second takes a free channel.
    CHECK(second->channel != first->channel);
}

TEST_CASE("A tracker note keeps off a channel whose fade tail is still ringing",
          "[voice][tracker][tails]") {
    // A fade of release_gain 8 per tick falls from full to 1/256 in 32 ticks:
    // 640 ms at 20 ms per tick. The channel is released at tick 24 and still
    // rings at tick 39, 300 ms later, when the fixed 250 ms window had already
    // called it quiet. The second channel's plain key-off ended at tick 10.
    midi2spc::SongIR song = trackerSongForAllocation(2);
    song.duration_ticks = 64;
    midi2spc::Note fading;
    fading.start_tick = 0;
    fading.duration_ticks = 24;
    fading.pitch = 60;
    fading.velocity = 100;
    fading.channel = 0;
    fading.release_gain = 8;
    song.tracks[0].notes.push_back(fading);
    song.tracks[1].notes.push_back({0, 10, 62, 100, 1});
    song.tracks[0].notes.push_back({39, 24, 64, 100, 0});

    const midi2spc::VoiceAllocationResult result =
        midi2spc::VoiceAllocator(midi2spc::OptimizerConfig{}).allocate(song);
    const auto first = std::find_if(
        result.allocations.begin(),
        result.allocations.end(),
        [](const midi2spc::AllocatedVoice& voice) { return voice.pitch == 60; }
    );
    const auto later = std::find_if(
        result.allocations.begin(),
        result.allocations.end(),
        [](const midi2spc::AllocatedVoice& voice) { return voice.pitch == 64; }
    );
    REQUIRE(first != result.allocations.end());
    REQUIRE(later != result.allocations.end());
    CHECK(later->channel != first->channel);
}

TEST_CASE("A tracker note reusing a just-released channel starts on its tick and ends the old note a tick early",
          "[voice][tracker][reuse]") {
    // Eight notes end at tick 24 on eight channels. The ninth note starts at
    // 24 on one of them. Its previous note ends a tick earlier, so the key-off
    // finishes its release before the newcomer, and the newcomer keeps its
    // exact onset instead of waiting a tick.
    midi2spc::SongIR song = trackerSongForAllocation(8);
    song.duration_ticks = 48;
    for (int track = 0; track < 8; ++track) {
        song.tracks[static_cast<std::size_t>(track)].notes.push_back(
            {0, 24, 48 + track, 100, track}
        );
    }
    song.tracks[0].notes.push_back({24, 24, 72, 100, 0});

    const midi2spc::VoiceAllocationResult result =
        midi2spc::VoiceAllocator(midi2spc::OptimizerConfig{}).allocate(song);
    const auto ninth = std::find_if(
        result.allocations.begin(),
        result.allocations.end(),
        [](const midi2spc::AllocatedVoice& voice) { return voice.pitch == 72; }
    );
    REQUIRE(ninth != result.allocations.end());
    CHECK(ninth->startTick == 24);
    const auto previous = std::find_if(
        result.allocations.begin(),
        result.allocations.end(),
        [&](const midi2spc::AllocatedVoice& voice) {
            return voice.channel == ninth->channel && voice.startTick == 0;
        }
    );
    REQUIRE(previous != result.allocations.end());
    CHECK(previous->durationTicks == 23);
}

TEST_CASE("A pattern channel returns to its home voice on each repeat",
          "[voice][tracker][stable]") {
    // Channel 0 plays more notes than channel 1, so it gets voice 0 and channel
    // 1 gets voice 1. Each repeat plays the same notes after a quiet gap.
    midi2spc::SongIR song = trackerSongForAllocation(2);
    song.duration_ticks = 240;
    const auto add = [&](int channel, std::int64_t start, int pitch) {
        midi2spc::Note note;
        note.start_tick = start;
        note.duration_ticks = 10;
        note.pitch = pitch;
        note.velocity = 100;
        note.channel = channel;
        note.pattern_channel = channel;
        song.tracks[static_cast<std::size_t>(channel)].notes.push_back(note);
    };
    for (const std::int64_t repeat : {0, 120}) {
        add(0, repeat, 60);
        add(1, repeat + 4, 64);
        add(0, repeat + 20, 62);
    }

    const midi2spc::VoiceAllocationResult result =
        midi2spc::VoiceAllocator(midi2spc::OptimizerConfig{}).allocate(song);
    const auto voiceAt = [&](std::int64_t start, int pitch) {
        const auto found = std::find_if(
            result.allocations.begin(),
            result.allocations.end(),
            [&](const midi2spc::AllocatedVoice& voice) {
                return voice.startTick == start && voice.pitch == pitch;
            }
        );
        return found == result.allocations.end() ? -1 : found->channel;
    };
    CHECK(voiceAt(0, 60) == voiceAt(120, 60));
    CHECK(voiceAt(4, 64) == voiceAt(124, 64));
    CHECK(voiceAt(20, 62) == voiceAt(140, 62));
    CHECK(voiceAt(0, 60) != voiceAt(4, 64));
}
