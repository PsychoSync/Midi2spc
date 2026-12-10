#include "midi2spc/BrrCodec.h"
#include "midi2spc/Compiler.h"
#include "midi2spc/SampleCountReducer.h"
#include "midi2spc/SpcCompiler.h"

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <vector>

namespace {

midi2spc::AllocatedScore makeDenseScore(std::size_t count) {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 100;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({0, "Dense", {}});
    for (std::size_t index = 0;
         index < count;
         ++index) {
        midi2spc::AllocatedVoice voice;
        voice.channel =
            static_cast<int>(index % 8);
        voice.trackIndex = 0;
        voice.originalNoteIndex = index;
        voice.startTick =
            static_cast<std::int64_t>(index / 8 * 2);
        voice.durationTicks = 1;
        voice.pitch =
            static_cast<int>(48 + index % 60);
        voice.velocity = 100;
        voice.srcn =
            static_cast<int>(index);
        voice.gmProgram =
            static_cast<int>(index);
        score.allocations.push_back(voice);
    }
    return score;
}

} // namespace

TEST_CASE("Compiler skips disabled tracks without rejecting analysis",
          "[stage7][tracks]") {
    midi2spc::SongIR song;
    song.duration_ticks = 100;
    song.ticks_per_quarter_note = 480;
    song.tracks = {
        {0, "Lead", {{0, 100, 60, 100, 0}}},
        {1, "Dense", {{0, 100, 36, 100, 1}}},
    };

    midi2spc::OptimizerConfig config;
    config.enableSampleMerging = false;
    config.extractHardwareEcho = false;
    config.enabledTracks = {true, false};

    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(song, config);

    REQUIRE(result.sourceSong.tracks.size() == 2);
    REQUIRE(result.optimizedSong.tracks.size() == 1);
    REQUIRE(result.originalPolyphony.max_simultaneous_notes == 1);
    REQUIRE(result.voiceAllocation.allocations.size() == 1);
}

TEST_CASE("Universal placeholder BRR is 18 bytes and pitch-adjusted",
          "[stage7][brr][placeholder]") {
    const midi2spc::PcmSample pcm =
        midi2spc::SampleBank::universalPlaceholder();
    const midi2spc::BrrSample brr =
        midi2spc::BrrEncoder::encode(pcm);

    REQUIRE(pcm.samples.size() == 32);
    REQUIRE(brr.bytes.size() == 18);
    REQUIRE(pcm.basePitch == 60);
    REQUIRE(pcm.sampleRate == 4'186);
}

TEST_CASE("SpcCompiler reports over-256 samples without throwing",
          "[stage7][samples][soft-limit]") {
    midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler().compile(
            makeDenseScore(300)
        );

    REQUIRE(result.exceedsMaxSampleCount);
    REQUIRE(result.sampleCount == 300);
    REQUIRE(result.data.empty());
    REQUIRE_FALSE(result.validSpcImage);
    REQUIRE_FALSE(result.blockers.empty());
}

TEST_CASE("Universal placeholder recovers a dense sample set",
          "[stage7][samples][placeholder]") {
    midi2spc::OptimizerConfig config;
    config.useUniversalPlaceholderBrr = true;

    midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(
            makeDenseScore(300)
        );

    REQUIRE(result.sampleCount == 1);
    REQUIRE(result.aramBudget.brr_sample_pool == 18);
    REQUIRE_FALSE(result.exceedsMaxSampleCount);
    REQUIRE(result.validSpcImage);
    REQUIRE(result.data.size() == 66'048);
}

TEST_CASE("SampleCountReducer respects the configured SRCN limit",
          "[stage7][samples][reducer]") {
    std::vector<midi2spc::SampleIdentity> identities;
    for (int index = 0; index < 80; ++index) {
        identities.push_back({
            index,
            index,
            index % 17 == 0,
            false
        });
    }

    midi2spc::OptimizerConfig config;
    config.enableSampleCountReduction = true;
    config.maxAllowedSamples = 8;
    config.shareSamplesAcrossSimilarGmPrograms = true;
    config.disableChordBakingWhenSampleLimited = true;

    const midi2spc::SampleCountReductionResult result =
        midi2spc::SampleCountReducer::reduce(
            identities,
            config
        );

    REQUIRE(result.requiredSampleCount <= 8);
    REQUIRE(result.assignment.size() == identities.size());
}

TEST_CASE("SpcCompiler reports ARAM overflow without throwing",
          "[stage7][aram][soft-limit]") {
    midi2spc::AllocatedScore score =
        makeDenseScore(1);
    score.allocations.front().gmProgram = 0;

    midi2spc::PcmSample huge;
    huge.sampleRate = 16'000;
    huge.basePitch = 60;
    huge.samples.resize(150'000);
    for (std::size_t index = 0;
         index < huge.samples.size();
         ++index) {
        huge.samples[index] =
            static_cast<std::int16_t>(index % 100);
    }
    midi2spc::SampleBank bank;
    bank.addSource(60, huge);

    midi2spc::OptimizerConfig config;
    midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config, bank).compile(score);

    REQUIRE(result.exceedsAramBudget);
    REQUIRE(result.aramBudget.used() > 65'536);
    REQUIRE(result.data.empty());
    REQUIRE_FALSE(result.validSpcImage);
}

TEST_CASE("Compiler removes empty tracks from optimization and reports it",
          "[stage7][tracks][empty]") {
    midi2spc::SongIR song;
    song.duration_ticks = 100;
    song.tracks = {
        {0, "Conductor", {}},
        {1, "Piano", {{0, 100, 60, 100, 0}}}
    };

    midi2spc::OptimizerConfig config;
    config.removeEmptyTracks = true;
    config.enableSampleMerging = false;
    config.extractHardwareEcho = false;

    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(song, config);

    REQUIRE(result.sourceSong.tracks.size() == 2);
    REQUIRE(result.optimizedSong.tracks.size() == 1);
    REQUIRE(result.optimizedSong.tracks.front().index == 1);
}
