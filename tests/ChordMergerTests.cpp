#include "midi2spc/ChordMerger.h"

#include <algorithm>
#include <catch2/catch_test_macros.hpp>
#include <catch2/catch_approx.hpp>

namespace {

midi2spc::SongIR makeExactTriads() {
    midi2spc::SongIR song;
    song.duration_ticks = 600;
    song.tracks.push_back({0, "Piano", {}});

    for (std::int64_t start = 0; start <= 400; start += 200) {
        song.tracks[0].notes.push_back({
            start, 120, 60, 100, 0
        });
        song.tracks[0].notes.push_back({
            start, 120, 64, 90, 0
        });
        song.tracks[0].notes.push_back({
            start, 120, 67, 80, 0
        });
    }

    return song;
}

midi2spc::SongIR makeTransposedTriads() {
    midi2spc::SongIR song;
    song.duration_ticks = 600;
    song.tracks.push_back({0, "Piano", {}});

    const int roots[] = {60, 62, 64};
    for (std::size_t index = 0; index < 3; ++index) {
        const std::int64_t start =
            static_cast<std::int64_t>(index) * 200;
        const int root = roots[index];
        song.tracks[0].notes.push_back({
            start, 120, root, 100, 0
        });
        song.tracks[0].notes.push_back({
            start, 120, root + 4, 90, 0
        });
        song.tracks[0].notes.push_back({
            start, 120, root + 7, 80, 0
        });
    }

    return song;
}

} // namespace

TEST_CASE("ChordMerger collapses recurring exact triads", "[chord][exact]") {
    midi2spc::OptimizerConfig config;
    config.enableSampleMerging = true;
    config.chordTickTolerance = 10;
    config.minChordOccurrences = 3;
    config.allowPitchShiftedChordReuse = false;
    config.defaultMergedSampleBytes = 2048;
    config.enableDynamicVoiceAllocation = false;

    midi2spc::ChordMerger merger(config);
    midi2spc::ChordMergeResult result =
        merger.merge(makeExactTriads());

    REQUIRE(result.recipes.size() == 1);
    REQUIRE(result.recipes.front().rootPitch == 60);
    REQUIRE(result.recipes.front().intervalSemitones ==
            std::vector<int>({0, 4, 7}));
    REQUIRE(result.recipes.front().occurrenceCount == 3);
    REQUIRE(result.recipes.front().sampleBytes == 2048);

    REQUIRE(result.song.tracks.size() == 1);
    REQUIRE(result.song.tracks.front().notes.size() == 3);
    REQUIRE(result.song.tracks.front().notes.front().pitch == 60);
    REQUIRE(result.song.tracks.front().notes.front().duration_ticks == 120);

    const midi2spc::PolyphonyStats stats =
        midi2spc::calculatePolyphony(result.song);
    REQUIRE(stats.max_simultaneous_notes == 1);
    REQUIRE(stats.average_voice_density ==
            Catch::Approx(0.6));
    REQUIRE(result.aramBudget.brr_sample_pool == 2048);
}

TEST_CASE("ChordMerger merges transposed triads with pitch reuse",
          "[chord][transposed]") {
    midi2spc::OptimizerConfig config;
    config.enableSampleMerging = true;
    config.chordTickTolerance = 10;
    config.minChordOccurrences = 3;
    config.allowPitchShiftedChordReuse = true;
    config.defaultMergedSampleBytes = 2048;
    config.enableDynamicVoiceAllocation = false;

    midi2spc::ChordMerger merger(config);
    midi2spc::ChordMergeResult result =
        merger.merge(makeTransposedTriads());

    REQUIRE(result.recipes.size() == 1);
    REQUIRE(result.recipes.front().rootPitch == 60);
    REQUIRE(result.recipes.front().intervalSemitones ==
            std::vector<int>({0, 4, 7}));
    REQUIRE(result.recipes.front().occurrenceCount == 3);
    REQUIRE(result.song.tracks.front().notes.size() == 3);

    REQUIRE(result.song.tracks.front().notes[0].pitch == 60);
    REQUIRE(result.song.tracks.front().notes[1].pitch == 62);
    REQUIRE(result.song.tracks.front().notes[2].pitch == 64);
    REQUIRE(result.aramBudget.brr_sample_pool == 2048);

    const midi2spc::PolyphonyStats stats =
        midi2spc::calculatePolyphony(result.song);
    REQUIRE(stats.max_simultaneous_notes == 1);
}

TEST_CASE(
    "ChordMerger keeps identical chord shapes from different instruments apart",
    "[chord][instrument]"
) {
    midi2spc::SongIR song;
    song.duration_ticks = 800;
    song.tracks.push_back({0, "Piano", {}});
    song.tracks.push_back({1, "Organ", {}});
    const auto addTriad =
        [](midi2spc::Track& track,
           std::int64_t start,
           int program,
           int channel) {
            const int pitches[] = {60, 64, 67};
            for (const int pitch : pitches) {
                midi2spc::Note note;
                note.start_tick = start;
                note.duration_ticks = 120;
                note.pitch = pitch;
                note.velocity = 100;
                note.channel = channel;
                note.gm_program = program;
                track.notes.push_back(note);
            }
        };
    for (std::int64_t start = 0; start <= 400; start += 200) {
        addTriad(song.tracks[0], start, 0, 0);
        addTriad(song.tracks[1], start + 100, 40, 1);
    }

    midi2spc::OptimizerConfig config;
    config.enableSampleMerging = true;
    config.enableDynamicVoiceAllocation = false;
    config.chordTickTolerance = 10;
    config.minChordOccurrences = 3;
    const midi2spc::ChordMergeResult result =
        midi2spc::ChordMerger(config).merge(song);

    REQUIRE(result.recipes.size() == 2);
    std::vector<int> programs;
    for (const midi2spc::MergedSampleRecipe& recipe :
         result.recipes) {
        programs.push_back(recipe.sourceProgram);
    }
    std::sort(programs.begin(), programs.end());
    REQUIRE(programs == std::vector<int>({0, 40}));
}
