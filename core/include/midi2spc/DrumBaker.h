#pragma once

#include "midi2spc/BrrCodec.h"
#include "midi2spc/SongIR.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

namespace midi2spc {

struct BakedDrumCombo {
    // Anchor (longest sample) first; the trigger plays at the anchor's pitch.
    std::vector<int> pitches;
    // Quantized level of each piece relative to the anchor, in dB.
    std::vector<double> gainsDb;
    std::size_t hitCount = 0;
    // Key-on triggers removed in total: hitCount * (pieces - 1).
    std::size_t voicesSaved = 0;
    std::size_t brrBytes = 0;
    std::size_t pcmFrames = 0;
    // Recipe index the combo's triggers carry in baked_sample_id.
    int recipeId = -1;
};

struct DrumBakePiece {
    int pitch = 0;
    std::string name;
    std::string samplePath;
    // Length of the bundled sample, as played.
    double seconds = 0.0;
    // Length at the bake rate, which the BRR cost is computed from.
    std::size_t frames = 0;
    // BRR bytes at the bake rate, the prototype's cost model.
    std::size_t soloBrrBytes = 0;
    // BRR bytes as the pack stores the sample (32 kHz), which is what the
    // S-DSP uses when the piece plays without baking.
    std::size_t storedBrrBytes = 0;
};

struct DrumBakeReport {
    std::size_t budgetBytes = 0;
    std::size_t bakedBytes = 0;
    // Solo BRR bytes of every drum piece that has a bundled sample, at the
    // bake rate, and as stored in the pack.
    std::size_t soloKitBytes = 0;
    std::size_t storedKitBytes = 0;
    std::vector<DrumBakePiece> pieces;
    std::size_t percussionNoteCount = 0;
    std::size_t clusterCount = 0;
    std::size_t triggersSaved = 0;
    std::vector<BakedDrumCombo> combos;
    // Onset clusters keyed by number of distinct pieces, before and after.
    std::map<int, std::size_t> polyphonyBefore;
    std::map<int, std::size_t> polyphonyAfter;
};

struct DrumBakeResult {
    SongIR song;
    // Recipes for the baked combos, numbered from the firstRecipeId passed to
    // bake(). Each trigger's baked_sample_id indexes this list.
    std::vector<MergedSampleRecipe> recipes;
    DrumBakeReport report;
};

struct DrumKnapsackItem {
    std::size_t brrBytes = 0;
    std::int64_t utility = 0;
};

// Exact 0-1 knapsack over 9-byte BRR blocks. Returns the chosen indices in
// ascending order.
[[nodiscard]] std::vector<std::size_t> solveDrumBakeKnapsack(
    const std::vector<DrumKnapsackItem>& items,
    std::size_t budgetBytes
);

// MIDI note name in the prototype's convention (C3 = 60), e.g. "C1" for 36.
[[nodiscard]] std::string drumBakeNoteName(int pitch);

// Gives each drum piece the bundled sample the automatic drum assignment
// would pick, unless the config already assigns one. Melodic tracks are left
// alone, unlike autoAssignBundledSamples. Baking needs these assignments.
void assignBundledDrumSamplesForBaking(
    OptimizerConfig& config,
    const SongIR& song,
    const SampleBank& bank
);

class DrumBaker {
public:
    DrumBaker(OptimizerConfig config, const SampleBank* sampleBank);

    // Returns the song unchanged unless enableDrumBaking is set. Percussion
    // pieces play a bundled sample or the SoundFont zone for their note; a
    // piece with neither cannot be baked and is left alone.
    [[nodiscard]] DrumBakeResult bake(
        const SongIR& song,
        int firstRecipeId = 0
    ) const;

private:
    OptimizerConfig config_;
    const SampleBank* sampleBank_ = nullptr;
};

} // namespace midi2spc
