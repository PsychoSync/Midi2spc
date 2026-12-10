#include "midi2spc/EchoOptimizer.h"

#include <catch2/catch_test_macros.hpp>

TEST_CASE("EchoOptimizer extracts regularly delayed quieter echoes",
          "[echo][hardware]") {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 60;
    song.tempo_events.push_back({0, 120.0});
    song.tracks.push_back({
        0,
        "Piano Echo",
        {
            {0, 6, 60, 100, 0},
            {24, 6, 60, 70, 0},
            {48, 6, 60, 40, 0}
        }
    });

    midi2spc::OptimizerConfig config;
    config.extractHardwareEcho = true;
    config.enableDynamicVoiceAllocation = false;
    config.maxEchoDelay = 15;

    midi2spc::EchoOptimizationResult result =
        midi2spc::EchoOptimizer(config).optimize(song);

    REQUIRE(result.removedNoteCount == 2);
    REQUIRE(result.song.tracks.front().notes.size() == 1);
    REQUIRE(result.parameters.edl == 2);
    REQUIRE(result.parameters.efb > 0);
    REQUIRE(result.parameters.evolLeft > 0);
    REQUIRE(result.parameters.evolRight ==
            result.parameters.evolLeft);
    REQUIRE(result.parameters.fir.size() == 8);
    REQUIRE(result.echoAramBytes == 4'096);
    REQUIRE(result.aramBudget.echo_buffer == 4'096);
}

TEST_CASE("EchoOptimizer strips a doubled quieter unison track",
          "[echo][unison]") {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 120;
    song.tracks.push_back({
        0, "Lead", {{0, 120, 72, 100, 0}}
    });
    song.tracks.push_back({
        1, "Lead Double", {{0, 120, 72, 45, 0}}
    });

    midi2spc::OptimizerConfig config;
    config.extractHardwareEcho = true;
    config.enableDynamicVoiceAllocation = false;
    config.maxEchoDelay = 15;

    midi2spc::EchoOptimizationResult result =
        midi2spc::EchoOptimizer(config).optimize(song);

    REQUIRE(result.removedNoteCount == 1);
    REQUIRE(result.song.tracks[0].notes.size() == 1);
    REQUIRE(result.song.tracks[1].notes.empty());
    REQUIRE(result.parameters.edl == 1);
    REQUIRE(result.echoAramBytes == 2'048);
}
