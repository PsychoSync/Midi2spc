#pragma once

#include "midi2spc/SongIR.h"

#include <cstddef>
#include <vector>

namespace midi2spc {

struct SampleIdentity {
    int sourceId = 0;
    int gmProgram = -1;
    bool bakedChord = false;
    bool percussion = false;
    std::string bundledSamplePath;
    bool locked = false;
    int gmBank = 0;
    int soundFontKey = -1;
};

struct SampleCountReductionResult {
    std::vector<SampleIdentity> samples;
    std::vector<std::size_t> assignment;
    std::vector<std::string> reasons;
    std::size_t requiredSampleCount = 0;
};

class SampleCountReducer {
public:
    [[nodiscard]] static SampleCountReductionResult reduce(
        const std::vector<SampleIdentity>& identities,
        const OptimizerConfig& config
    );
};

} // namespace midi2spc
