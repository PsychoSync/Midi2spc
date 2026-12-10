#include "midi2spc/Compiler.h"
#include "midi2spc/DrumDetector.h"
#include "midi2spc/SongIR.h"

#include "MidiFile.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <set>

namespace {

std::filesystem::path makeDrumMidi() {
    smf::MidiFile midi;
    midi.setTicksPerQuarterNote(480);
    midi.addTrack(2);
    midi.addTrackName(0, 0, "Drum Test");
    midi.addTempo(0, 0, 120.0);

    midi.addTrackName(1, 0, "Rhythm One");
    midi.addNoteOn(1, 0, 9, 36, 110);
    midi.addNoteOff(1, 60, 9, 36, 64);
    midi.addNoteOn(1, 120, 9, 38, 105);
    midi.addNoteOff(1, 180, 9, 38, 64);

    midi.addTrackName(2, 0, "XG Kit");
    midi.addController(2, 0, 3, 0, 120);
    midi.addPatchChange(2, 1, 3, 0);
    midi.addNoteOn(2, 240, 3, 42, 90);
    midi.addNoteOff(2, 280, 3, 42, 64);
    midi.addNoteOn(2, 360, 3, 49, 95);
    midi.addNoteOff(2, 600, 3, 49, 64);
    midi.sortTracks();

    const std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        "midi2spc_drum_detection.mid";
    REQUIRE(midi.write(path.string()));
    return path;
}

midi2spc::SongIR makeFilterSong() {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 720;
    song.tracks.push_back({
        0,
        "Drum Kit",
        {},
        0,
        {9},
        {},
        "GM Percussion Kit",
        true,
        "MIDI Ch 10"
    });

    const int pieces[] = {36, 38, 42, 45, 49, 54};
    for (int index = 0; index < 6; ++index) {
        song.tracks[0].notes.push_back({
            static_cast<std::int64_t>(index * 100),
            20,
            pieces[index],
            100,
            9,
            0,
            -1,
            true
        });
    }
    return song;
}

} // namespace

TEST_CASE("DrumDetector identifies Channel 10 and XG bank drums",
          "[drums][detection]") {
    const midi2spc::SongIR song =
        midi2spc::parseMidiFile(
            makeDrumMidi().string()
        );

    REQUIRE(song.tracks.size() == 3);
    REQUIRE(song.tracks[1].isDrumTrack);
    REQUIRE(song.tracks[1].drumDetectionReason ==
            "MIDI Ch 10");
    REQUIRE(song.tracks[1].notes.front().is_percussion);

    REQUIRE(song.tracks[2].isDrumTrack);
    REQUIRE(song.tracks[2].drumDetectionReason ==
            "XG/GS Drum Bank");
    REQUIRE(song.tracks[2].notes.front().is_percussion);

    const std::vector<midi2spc::DrumKitPieceUsage> usage =
        midi2spc::DrumDetector::analyze(song);
    REQUIRE(usage.size() == 4);
}

TEST_CASE(
    "Melodic instrument names override accidental drum heuristics",
    "[drums][detection]"
) {
    midi2spc::SongIR song;

    midi2spc::Track piano;
    piano.index = 0;
    piano.name = "Piano Melody";
    piano.channels = {9};
    piano.programs = {0};
    piano.gm_instrument_name =
        "GM Percussion Kit";
    piano.channelMetadata.push_back({
        9,
        -1,
        -1,
        {0},
        false,
        false,
        false,
        ""
    });
    for (int index = 0; index < 8; ++index) {
        piano.notes.push_back({
            index * 120,
            20,
            36 + (index % 2) * 6,
            100,
            9
        });
    }
    song.tracks.push_back(std::move(piano));

    midi2spc::Track synthBass;
    synthBass.index = 1;
    synthBass.name = "Synth Bass Pattern";
    synthBass.channels = {3};
    synthBass.programs = {38};
    synthBass.gm_instrument_name =
        "Synth Bass 1";
    synthBass.channelMetadata.push_back({
        3,
        7,
        0,
        {38},
        false,
        false,
        false,
        ""
    });
    for (int index = 0; index < 8; ++index) {
        synthBass.notes.push_back({
            index * 120,
            20,
            36 + (index % 2) * 6,
            100,
            3
        });
    }
    song.tracks.push_back(std::move(synthBass));

    const midi2spc::SongIR detected =
        midi2spc::DrumDetector::detect(song);
    REQUIRE_FALSE(detected.tracks[0].isDrumTrack);
    REQUIRE(
        detected.tracks[0].drumDetectionReason ==
        "Melodic Instrument Name"
    );
    REQUIRE_FALSE(
        detected.tracks[0].notes.front()
            .is_percussion
    );
    REQUIRE(
        detected.tracks[0].gm_instrument_name ==
        "Piano Melody"
    );
    REQUIRE_FALSE(detected.tracks[1].isDrumTrack);
    REQUIRE_FALSE(
        detected.tracks[1].notes.front()
            .is_percussion
    );
}

TEST_CASE("Essential drum filter strips tom cymbal and aux samples",
          "[drums][filter][resources]") {
    midi2spc::OptimizerConfig all;
    all.enableSampleMerging = false;
    all.extractHardwareEcho = false;
    const midi2spc::CompilationResult unfiltered =
        midi2spc::Compiler().compile(
            makeFilterSong(),
            all
        );

    midi2spc::OptimizerConfig essential = all;
    essential.mutedDrumNotes = {45, 49, 54};
    const midi2spc::CompilationResult filtered =
        midi2spc::Compiler().compile(
            makeFilterSong(),
            essential
        );

    REQUIRE(unfiltered.drumKit.size() == 6);
    REQUIRE(unfiltered.spc.sampleCount == 6);
    REQUIRE(filtered.spc.sampleCount == 3);
    REQUIRE(filtered.voiceAllocation.allocations.size() == 3);
    REQUIRE(filtered.spc.aramBudget.brr_sample_pool <
            unfiltered.spc.aramBudget.brr_sample_pool);
    REQUIRE(filtered.spc.aramBudget.used() <
            unfiltered.spc.aramBudget.used());

    std::set<int> remainingPitches;
    for (const midi2spc::AllocatedVoice& voice :
         filtered.voiceAllocation.allocations) {
        remainingPitches.insert(voice.pitch);
    }
    REQUIRE(remainingPitches ==
            std::set<int>({36, 38, 42}));
}
