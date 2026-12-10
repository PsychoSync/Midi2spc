#pragma once

#include "midi2spc/SongIR.h"

#include <cstdint>
#include <utility>
#include <vector>

namespace midi2spc {

struct SongSplitRange {
    std::int64_t startTick = 0;
    std::int64_t endTick = 0;
    double startSeconds = 0.0;
    double endSeconds = 0.0;
    int startBar = 0;
    int endBar = 0;
};

class SongSplitter {
public:
    [[nodiscard]] static std::vector<SongSplitRange> ranges(
        const SongIR& song,
        const OptimizerConfig& config
    );

    [[nodiscard]] static SongIR slice(
        const SongIR& song,
        const SongSplitRange& range
    );
};

} // namespace midi2spc
