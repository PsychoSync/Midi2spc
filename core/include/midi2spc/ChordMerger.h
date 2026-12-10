#pragma once

#include "midi2spc/SongIR.h"

#include <vector>

namespace midi2spc {

struct ChordMergeResult {
    SongIR song;
    std::vector<MergedSampleRecipe> recipes;
    AramBudget aramBudget;
};

class ChordMerger {
public:
    explicit ChordMerger(OptimizerConfig config = {});

    [[nodiscard]] ChordMergeResult merge(const SongIR& song) const;

private:
    OptimizerConfig config_;
};

} // namespace midi2spc
