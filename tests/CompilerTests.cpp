#include "midi2spc/Compiler.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <map>
#include <set>

TEST_CASE("Compiler exposes one-pass Helio integration API",
          "[compiler][public-api]") {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 480;
    song.tempo_events.push_back({0, 120.0});
    song.tracks.push_back({
        0,
        "Lead",
        {{0, 240, 72, 100, 0}}
    });

    midi2spc::OptimizerConfig config;
    config.enableSampleMerging = false;
    config.extractHardwareEcho = false;
    config.enableHocketChannelPacking = true;

    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(song, config);

    REQUIRE(result.sourceSong.tracks.size() == 1);
    REQUIRE(result.optimizedSong.tracks.size() == 1);
    REQUIRE(result.originalPolyphony.max_simultaneous_notes == 1);
    REQUIRE(result.compactedPolyphony.max_simultaneous_notes == 1);
    REQUIRE(result.voiceAllocation.allocations.size() == 1);
    REQUIRE(result.spc.data.size() == 66'048);
    REQUIRE(result.spc.aramBudget.within_limit());
}

TEST_CASE("Section mutes filter melodic and percussion notes independently",
          "[compiler][section-mute]") {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 480;
    song.tempo_events.push_back({0, 120.0});
    song.tracks.push_back({0, "Mixed", {{0, 120, 60, 100, 0}, {0, 120, 36, 100, 9}}});
    song.tracks[0].channels = {0, 9};
    song.tracks[0].channelMetadata = {{0}, {9}};
    midi2spc::OptimizerConfig config;
    config.enableSampleMerging = false;
    config.extractHardwareEcho = false;

    config.disableMelodicNotes = true;
    auto drumsOnly = midi2spc::Compiler().compile(song, config);
    REQUIRE(drumsOnly.voiceAllocation.allocations.size() == 1);
    REQUIRE(drumsOnly.voiceAllocation.allocations.front().isPercussion);

    config.disableMelodicNotes = false;
    config.disablePercussionNotes = true;
    auto melodyOnly = midi2spc::Compiler().compile(song, config);
    REQUIRE(melodyOnly.voiceAllocation.allocations.size() == 1);
    REQUIRE_FALSE(melodyOnly.voiceAllocation.allocations.front().isPercussion);

    config.disableMelodicNotes = true;
    auto silent = midi2spc::Compiler().compile(song, config);
    REQUIRE(silent.voiceAllocation.allocations.empty());
}

TEST_CASE("Compiler reports channel-steal timeline events",
          "[compiler][visualizer][steal]") {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 100;
    song.tracks.push_back({0, "Dense Piano", {}});
    for (int note = 0; note < 12; ++note) {
        song.tracks[0].notes.push_back({
            0,
            100,
            48 + note,
            100,
            note
        });
    }

    midi2spc::OptimizerConfig config;
    config.enableSampleMerging = false;
    config.extractHardwareEcho = false;
    config.enableHocketChannelPacking = false;
    config.enableSmartVoiceStealing = true;

    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(song, config);

    REQUIRE(result.voiceAllocation.allocations.size() == 12);
    REQUIRE(result.voiceAllocation.droppedNoteCount == 0);
    REQUIRE(result.voiceAllocation.truncatedNoteCount >= 4);
    REQUIRE(result.voiceAllocation.stealEvents.size() >= 4);
    REQUIRE(result.voiceAllocation.stealEvents.front().channel >= 0);
    REQUIRE(result.voiceAllocation.stealEvents.front().channel <= 7);
}

TEST_CASE(
    "Compiler does not merge disabled source tracks and compiles split parts",
    "[compiler][merge][split]"
) {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 1'920;
    song.tempo_events.push_back({0, 120.0});
    song.tracks.push_back({
        0,
        "Muted",
        {{0, 240, 60, 100, 0}}
    });
    song.tracks.push_back({
        1,
        "Enabled",
        {
            {0, 240, 72, 100, 0},
            {960, 240, 74, 100, 0}
        }
    });

    midi2spc::OptimizerConfig config;
    config.enableSampleMerging = false;
    config.extractHardwareEcho = false;
    config.enableHocketChannelPacking = false;
    config.enabledTracks = {false, true};
    config.mergedTrackTargets[0] = 1;
    config.splitIntoParts = true;
    config.splitPartCount = 2;
    config.splitMode = midi2spc::SplitMode::EqualParts;

    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(song, config);
    REQUIRE(
        result.originalPolyphony
            .max_simultaneous_notes == 1
    );
    REQUIRE(result.splitParts.size() == 2);
    REQUIRE(
        result.splitParts[0]
            .aramBudget.used() > 0
    );
    REQUIRE(
        result.splitParts[1]
            .aramBudget.used() > 0
    );
    REQUIRE(
        midi2spc::trackMergeConflictWarnings(
            song,
            {0, 1}
        ).empty()
    );
}

TEST_CASE(
    "Bach-like 32-bar two-track channel-one pattern preserves 512 note-ons",
    "[compiler][fidelity][bach]"
) {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 32 * 4 * 480;
    song.tempo_events.push_back({0, 120.0});
    song.tracks.push_back({
        0,
        "Piano right",
        {}
    });
    song.tracks.push_back({
        1,
        "Piano left",
        {}
    });
    for (int bar = 0; bar < 32; ++bar) {
        const std::int64_t barStart =
            static_cast<std::int64_t>(bar) *
            4 * 480;
        for (int note = 0; note < 12; ++note) {
            midi2spc::Note source{
                barStart +
                    note * 160,
                150,
                60 + note % 7,
                96,
                0
            };
            source.source_midi_channel = 0;
            song.tracks[0].notes.push_back(
                source
            );
        }
        for (int half = 0; half < 2; ++half) {
            for (int voice = 0; voice < 2;
                 ++voice) {
                midi2spc::Note source{
                    barStart +
                        half * 2 * 480,
                    2 * 480 - 10,
                    36 + half * 7 + voice * 4,
                    96,
                    0
                };
                source.source_midi_channel = 0;
                song.tracks[1].notes.push_back(
                    source
                );
            }
        }
        song.sustain_spans.push_back({
            0,
            0,
            barStart,
            barStart + 4 * 480
        });
        song.sustain_spans.push_back({
            1,
            0,
            barStart,
            barStart + 4 * 480
        });
    }

    midi2spc::OptimizerConfig config;
    config.enableDynamicVoiceAllocation = true;
    config.useAllAvailableVoices = false;
    config.enableSampleMerging = true;
    config.extractHardwareEcho = true;
    config.enableHocketChannelPacking = false;
    config.useUniversalPlaceholderBrr = true;

    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(
            song,
            config
        );
    REQUIRE(
        result.voiceAllocation
            .allocations.size() == 512
    );
    REQUIRE(
        result.voiceAllocation
            .preservedAllNoteOns
    );
    REQUIRE(
        result.voiceAllocation
            .droppedNoteCount == 0
    );
    REQUIRE(
        result.voiceAllocation
            .truncatedNoteCount == 0
    );
    REQUIRE(
        result.spc.emittedNoteOnCount == 512
    );
    REQUIRE(result.spc.validSpcImage);

    std::map<int, std::set<int>>
        channelsByTrack;
    std::map<int, std::size_t>
        sourcePitchCounts;
    for (const midi2spc::Track& track :
         song.tracks) {
        for (const midi2spc::Note& note :
             track.notes) {
            ++sourcePitchCounts[note.pitch];
        }
    }
    for (const midi2spc::AllocatedVoice& voice :
         result.voiceAllocation.allocations) {
        channelsByTrack[voice.trackIndex]
            .insert(voice.channel);
        REQUIRE(
            voice.sourceMidiChannel == 0
        );
    }
    REQUIRE(
        channelsByTrack.at(0) ==
        std::set<int>{0}
    );
    REQUIRE(
        channelsByTrack.at(1) ==
        std::set<int>{1, 2}
    );
    REQUIRE(
        result.spc.emittedPitchCounts ==
        sourcePitchCounts
    );
}

TEST_CASE(
    "Compiler removes individually disabled track effects",
    "[compiler][effects]"
) {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 480;
    song.tempo_events.push_back({0, 120.0});
    song.tracks.push_back({
        0,
        "Effect Track",
        {{0, 240, 60, 100, 0}}
    });
    song.controller_events = {
        {0, 0, 10, 10, 32, false},
        {0, 0, 20, 128, 256, true}
    };
    song.sustain_spans.push_back({
        0,
        0,
        0,
        240
    });

    midi2spc::OptimizerConfig config;
    config.enableSampleMerging = false;
    config.extractHardwareEcho = false;
    config.disabledTrackEffects[0] =
        {10, 128, 64};
    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(
            song,
            config
        );

    REQUIRE(
        result.optimizedSong
            .controller_events.empty()
    );
    REQUIRE(
        result.optimizedSong
            .sustain_spans.empty()
    );
}

TEST_CASE(
    "Automatic capacity splitting produces exportable parts",
    "[compiler][split][capacity]"
) {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 14'000 * 240;
    song.tempo_events.push_back({0, 120.0});
    song.tracks.push_back({
        0,
        "Long Sequence",
        {}
    });
    // Raw notes cost about 5 bytes now, so the song needs about 14,000 of them
    // to overflow 64 KB and split.
    for (int index = 0;
         index < 14'000;
         ++index) {
        song.tracks[0].notes.push_back({
            static_cast<std::int64_t>(
                index * 240
            ),
            200,
            60 + index % 12,
            96,
            0
        });
    }
    midi2spc::OptimizerConfig config;
    config.splitIntoParts = true;
    config.splitMode =
        midi2spc::SplitMode::AutoCapacity;
    config.useUniversalPlaceholderBrr = true;
    config.enableSampleMerging = false;
    config.extractHardwareEcho = false;
    config.enableHocketChannelPacking = false;
    config.enableSequenceCompression = false;
    config.enableDynamicVoiceAllocation = true;
    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(
            song,
            config
        );
    REQUIRE(result.splitParts.size() > 1);
    REQUIRE(std::all_of(
        result.splitParts.begin(),
        result.splitParts.end(),
        [](const midi2spc::CompilationResult::
               SplitPart& part) {
            return part.canExportSpc &&
                   part.aramBudget.used() <=
                       midi2spc::AramBudget::
                           capacity;
        }
    ));
}
