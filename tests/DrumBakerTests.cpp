#include "midi2spc/DrumBaker.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace {

constexpr const char* kKickPath = "Drum Kit/Acoustic/Kick Dry.brr";
constexpr const char* kSnarePath = "Drum Kit/Acoustic/Snare 1.brr";
constexpr std::int64_t kSpacing = 480;

void addDrumHit(
    midi2spc::Track& track,
    std::int64_t tick,
    int pitch,
    int velocity,
    const std::string& path
) {
    midi2spc::Note note;
    note.start_tick = tick;
    note.duration_ticks = 120;
    note.pitch = pitch;
    note.velocity = velocity;
    note.channel = 9;
    note.is_percussion = true;
    note.bundled_sample_path = path;
    track.notes.push_back(note);
}

// Each entry is one simultaneous kick + snare hit, spaced well beyond the
// onset window so every entry is its own cluster.
midi2spc::SongIR makeKickSnareSong(
    const std::vector<std::pair<int, int>>& velocities
) {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.tracks.push_back({0, "Drums", {}});
    std::int64_t tick = 0;
    for (const auto& [kickVelocity, snareVelocity] : velocities) {
        addDrumHit(song.tracks[0], tick, 36, kickVelocity, kKickPath);
        addDrumHit(song.tracks[0], tick, 38, snareVelocity, kSnarePath);
        tick += kSpacing;
    }
    return song;
}

midi2spc::OptimizerConfig bakingConfig(int minHits) {
    midi2spc::OptimizerConfig config;
    config.enableDrumBaking = true;
    config.drumBakeMinHits = minHits;
    return config;
}

std::size_t triggerCount(const midi2spc::SongIR& song) {
    std::size_t count = 0;
    for (const midi2spc::Track& track : song.tracks) {
        for (const midi2spc::Note& note : track.notes) {
            count += note.baked_sample_id >= 0 ? 1 : 0;
        }
    }
    return count;
}

std::size_t noteCount(const midi2spc::SongIR& song) {
    std::size_t count = 0;
    for (const midi2spc::Track& track : song.tracks) {
        count += track.notes.size();
    }
    return count;
}

} // namespace

TEST_CASE("Repeated kick and snare bakes to one trigger within budget",
          "[drum-bake]") {
    midi2spc::SampleBank bank;
    bank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    const midi2spc::OptimizerConfig config = bakingConfig(5);
    const midi2spc::SongIR song =
        makeKickSnareSong(std::vector<std::pair<int, int>>(6, {100, 96}));

    const midi2spc::DrumBakeResult result =
        midi2spc::DrumBaker(config, &bank).bake(song, 0);

    REQUIRE(result.report.combos.size() == 1);
    const midi2spc::BakedDrumCombo& combo = result.report.combos.front();
    CHECK(combo.hitCount == 6);
    CHECK(combo.voicesSaved == 6);
    CHECK(combo.pitches.size() == 2);
    CHECK(std::count(combo.pitches.begin(), combo.pitches.end(), 36) == 1);
    CHECK(std::count(combo.pitches.begin(), combo.pitches.end(), 38) == 1);
    CHECK(result.report.bakedBytes <= config.drumBakeBudgetBytes);
    CHECK(result.report.bakedBytes == combo.brrBytes);

    REQUIRE(result.song.tracks.size() == 1);
    CHECK(noteCount(result.song) == 6);
    CHECK(triggerCount(result.song) == 6);
    for (const midi2spc::Note& note : result.song.tracks[0].notes) {
        CHECK(note.bundled_sample_path.empty());
        CHECK(note.baked_sample_id == combo.recipeId);
        CHECK(note.pitch == combo.pitches.front());
    }

    REQUIRE(result.recipes.size() == 1);
    REQUIRE(result.recipes.front().bakedPcm != nullptr);
    CHECK(result.recipes.front().bakedPcm->samples.size() == combo.pcmFrames);
    CHECK(result.recipes.front().sampleBytes == combo.brrBytes);
}

TEST_CASE("Velocities within one dB step group, larger gaps do not",
          "[drum-bake]") {
    midi2spc::SampleBank bank;
    bank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    midi2spc::OptimizerConfig config = bakingConfig(3);

    // 96 and 99 are within half a dB of each other and quantize to the same
    // level; 85 is about 2.8 dB quieter and must stay a separate combo.
    std::vector<std::pair<int, int>> velocities;
    velocities.insert(velocities.end(), 3, {100, 96});
    velocities.insert(velocities.end(), 3, {100, 99});
    velocities.insert(velocities.end(), 3, {100, 85});
    const midi2spc::SongIR song = makeKickSnareSong(velocities);

    const midi2spc::DrumBakeResult result =
        midi2spc::DrumBaker(config, &bank).bake(song, 0);

    REQUIRE(result.report.combos.size() == 2);
    std::vector<std::size_t> hitCounts;
    for (const midi2spc::BakedDrumCombo& combo : result.report.combos) {
        hitCounts.push_back(combo.hitCount);
    }
    std::sort(hitCounts.begin(), hitCounts.end());
    CHECK(hitCounts == std::vector<std::size_t>{3, 6});
}

TEST_CASE("Nothing is baked below the minimum hit count", "[drum-bake]") {
    midi2spc::SampleBank bank;
    bank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    const midi2spc::OptimizerConfig config = bakingConfig(5);
    const midi2spc::SongIR song =
        makeKickSnareSong(std::vector<std::pair<int, int>>(4, {100, 96}));

    const midi2spc::DrumBakeResult result =
        midi2spc::DrumBaker(config, &bank).bake(song, 0);

    CHECK(result.report.combos.empty());
    CHECK(result.recipes.empty());
    CHECK(triggerCount(result.song) == 0);
    CHECK(noteCount(result.song) == noteCount(song));
}

TEST_CASE("Disabled drum baking leaves the song untouched", "[drum-bake]") {
    midi2spc::SampleBank bank;
    bank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    midi2spc::OptimizerConfig config = bakingConfig(5);
    config.enableDrumBaking = false;
    const midi2spc::SongIR song =
        makeKickSnareSong(std::vector<std::pair<int, int>>(8, {100, 96}));

    const midi2spc::DrumBakeResult result =
        midi2spc::DrumBaker(config, &bank).bake(song, 0);

    CHECK(result.report.combos.empty());
    CHECK(noteCount(result.song) == noteCount(song));
    CHECK(triggerCount(result.song) == 0);
}

TEST_CASE("Knapsack picks the pair that beats the single best item",
          "[drum-bake]") {
    // Capacity is 10 blocks. The 6-block item has the highest utility alone,
    // but the two 5-block items together are worth more.
    const std::vector<midi2spc::DrumKnapsackItem> items{
        {6 * 9, 30},
        {5 * 9, 25},
        {5 * 9, 25},
    };

    const std::vector<std::size_t> chosen =
        midi2spc::solveDrumBakeKnapsack(items, 10 * 9);

    CHECK(chosen == std::vector<std::size_t>{1, 2});
}
