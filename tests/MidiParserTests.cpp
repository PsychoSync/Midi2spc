#include "midi2spc/SongIR.h"

#include "MidiFile.h"

#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

#include <algorithm>
#include <filesystem>
#include <iostream>

namespace {

std::filesystem::path createPianoMidi() {
    smf::MidiFile midi;
    midi.setTicksPerQuarterNote(480);
    midi.addTrack(2);

    midi.addTrackName(0, 0, "Piano Conductor");
    midi.addTempo(0, 0, 120.0);
    midi.addTimeSignature(0, 0, 4, 4);

    midi.addTrackName(1, 0, "Piano Left");
    midi.addPatchChange(1, 0, 0, 33);
    midi.addNoteOn(1, 0, 0, 60, 96);
    midi.addNoteOn(1, 480, 0, 55, 88);
    midi.addNoteOff(1, 960, 0, 60, 64);
    midi.addNoteOff(1, 960, 0, 55, 64);

    midi.addTrackName(2, 0, "Piano Right");
    midi.addNoteOn(2, 240, 0, 64, 104);
    midi.addNoteOff(2, 720, 0, 64, 64);

    midi.addSustainPedalOn(2, 120, 0);
    midi.addSustainPedalOff(2, 840, 0);

    midi.sortTracks();

    auto path = std::filesystem::temp_directory_path() /
                "midi2spc_multi_track_piano.mid";
    REQUIRE(midi.write(path.string()));
    return path;
}

std::filesystem::path createMultichannelMidi() {
    smf::MidiFile midi;
    midi.setTicksPerQuarterNote(480);
    midi.addTrackName(0, 0, "Six Channel Format 0");
    midi.addTempo(0, 0, 120.0);
    for (int channel = 0; channel < 6; ++channel) {
        midi.addPatchChange(
            0,
            channel,
            channel,
            channel
        );
        midi.addNoteOn(
            0,
            120,
            channel,
            60 + channel,
            90
        );
        midi.addNoteOff(
            0,
            240,
            channel,
            60 + channel,
            64
        );
    }
    midi.addSustainPedalOn(0, 100, 2);
    midi.addSustainPedalOff(0, 300, 2);
    midi.sortTracks();
    const auto path =
        std::filesystem::temp_directory_path() /
        "midi2spc_six_channel.mid";
    REQUIRE(midi.write(path.string()));
    return path;
}

} // namespace

TEST_CASE("Parses a multi-track piano MIDI into SongIR", "[parser][piano]") {
    const std::filesystem::path midi_path = createPianoMidi();

    const midi2spc::SongIR song =
        midi2spc::parseMidiFile(midi_path.string());

    REQUIRE(song.ticks_per_quarter_note == 480);
    REQUIRE(song.tracks.size() == 3);
    REQUIRE(song.tempo_events.size() == 1);
    REQUIRE(song.tempo_events.front().bpm == Catch::Approx(120.0));
    REQUIRE(song.time_signatures.size() == 1);
    REQUIRE(song.time_signatures.front().numerator == 4);
    REQUIRE(song.time_signatures.front().denominator == 4);
    REQUIRE(song.tracks[1].name == "Piano Left");
    REQUIRE(song.tracks[1].notes.size() == 2);
    REQUIRE(song.tracks[1].channels ==
            std::vector<int>({0}));
    REQUIRE(song.tracks[1].programs ==
            std::vector<int>({33}));
    REQUIRE(song.tracks[1].gm_instrument_name ==
            "Electric Bass (finger)");
    REQUIRE(song.tracks[1].notes.front().gm_program == 33);
    REQUIRE(song.tracks[2].name == "Piano Right");
    REQUIRE(song.tracks[2].notes.size() == 1);
    REQUIRE(song.sustain_spans.size() == 1);
    REQUIRE(song.sustain_spans.front().start_tick == 120);
    REQUIRE(song.sustain_spans.front().end_tick == 840);

    std::size_t note_count = 0;
    for (const midi2spc::Track& track : song.tracks) {
        note_count += track.notes.size();
    }
    REQUIRE(note_count == 3);

    const midi2spc::PolyphonyStats stats =
        midi2spc::calculatePolyphony(song);

    std::cout
        << "Polyphony statistics: max simultaneous notes="
        << stats.max_simultaneous_notes
        << ", average voice density="
        << std::fixed
        << stats.average_voice_density
        << '\n';

    REQUIRE(stats.max_simultaneous_notes == 3);
    REQUIRE(stats.average_voice_density == Catch::Approx(2.0));
}

TEST_CASE("ARAM budget reports usage and overflow", "[aram]") {
    midi2spc::AramBudget budget;
    budget.driver_code = 8'000;
    budget.echo_buffer = 16'000;
    budget.sample_directory = 512;
    budget.sequence_bytecode = 4'000;
    budget.brr_sample_pool = 40'000;

    REQUIRE(budget.used() == 68'512);
    REQUIRE(budget.overflow() == 2'976);
    REQUIRE_FALSE(budget.within_limit());
    REQUIRE(budget.remaining() == 0);
}

TEST_CASE(
    "Parser separates SMF tracks into logical MIDI channel tracks",
    "[parser][channels]"
) {
    const midi2spc::SongIR song =
        midi2spc::parseMidiFile(
            createMultichannelMidi().string()
        );
    REQUIRE(song.tracks.size() == 6);
    REQUIRE(song.sustain_spans.size() == 1);
    REQUIRE(song.sustain_spans.front().track == 2);
    REQUIRE(song.sustain_spans.front().channel == 2);
    for (int channel = 0; channel < 6; ++channel) {
        REQUIRE(
            song.tracks[
                static_cast<std::size_t>(channel)
            ].channels ==
            std::vector<int>({channel})
        );
        REQUIRE(
            song.tracks[
                static_cast<std::size_t>(channel)
            ].notes.size() == 1
        );
        REQUIRE(
            song.tracks[
                static_cast<std::size_t>(channel)
            ].notes.front().source_midi_channel ==
            channel
        );
        REQUIRE(
            song.tracks[
                static_cast<std::size_t>(channel)
            ].programs ==
            std::vector<int>({channel})
        );
    }
}

TEST_CASE(
    "Parser preserves SF2 bank selection on note events",
    "[parser][soundfont][bank]"
) {
    smf::MidiFile midi;
    midi.setTicksPerQuarterNote(480);
    midi.addController(0, 0, 0, 0, 7);
    midi.addPatchChange(0, 0, 0, 3);
    midi.addNoteOn(0, 120, 0, 60, 100);
    midi.addNoteOff(0, 240, 0, 60, 64);
    const auto path =
        std::filesystem::temp_directory_path() /
        "midi2spc_bank_select.mid";
    REQUIRE(midi.write(path.string()));

    const midi2spc::SongIR song =
        midi2spc::parseMidiFile(path.string());
    REQUIRE(song.tracks.size() == 1);
    REQUIRE(song.tracks.front().notes.size() == 1);
    REQUIRE(
        song.tracks.front().notes.front().gm_bank ==
        7
    );
    REQUIRE(
        song.tracks.front().notes.front().gm_program ==
        3
    );
}

TEST_CASE(
    "Parser applies RPN pitch-bend sensitivity to bend events",
    "[parser][pitchbend][rpn]"
) {
    smf::MidiFile midi;
    midi.setTicksPerQuarterNote(480);
    midi.addController(0, 0, 0, 101, 0);
    midi.addController(0, 0, 0, 100, 0);
    midi.addController(0, 0, 0, 6, 12);
    midi.addPitchBend(0, 120, 0, 1.0);
    midi.addNoteOn(0, 120, 0, 60, 100);
    midi.addNoteOff(0, 240, 0, 60, 64);
    const auto path =
        std::filesystem::temp_directory_path() /
        "midi2spc_pitchbend_rpn.mid";
    REQUIRE(midi.write(path.string()));

    const midi2spc::SongIR song =
        midi2spc::parseMidiFile(path.string());
    const auto bend = std::find_if(
        song.controller_events.begin(),
        song.controller_events.end(),
        [](const midi2spc::ControllerEvent& event) {
            return event.pitchBend;
        }
    );
    REQUIRE(bend != song.controller_events.end());
    REQUIRE(bend->pitchBendRange == 12.0);
    REQUIRE(bend->value > 11 * 256);
    REQUIRE(bend->value <= 12 * 256);
}

TEST_CASE(
    "Notes without a note-off keep sounding to the end of their track",
    "[parser][notes]"
) {
    smf::MidiFile midi;
    midi.setTicksPerQuarterNote(480);
    midi.addNoteOn(0, 0, 0, 60, 100);
    midi.addNoteOff(0, 480, 0, 60, 64);
    midi.addNoteOn(0, 960, 0, 62, 100);
    midi.addController(0, 1200, 0, 7, 100);
    midi.addNoteOn(0, 1200, 0, 64, 100);
    midi.addNoteOff(0, 1200, 0, 64, 0);
    const auto path =
        std::filesystem::temp_directory_path() /
        "midi2spc_unterminated_note.mid";
    REQUIRE(midi.write(path.string()));

    const midi2spc::SongIR song =
        midi2spc::parseMidiFile(path.string());
    const auto& notes = song.tracks.front().notes;
    REQUIRE(notes.size() == 3);
    REQUIRE(notes[0].duration_ticks == 480);
    REQUIRE(notes[1].start_tick == 960);
    REQUIRE(notes[1].duration_ticks == 240);
    REQUIRE(notes[2].start_tick == 1200);
    REQUIRE(notes[2].duration_ticks == 1);
}
