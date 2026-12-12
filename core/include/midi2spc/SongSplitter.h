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

// Seconds from the song's start to `tick`, following its tempo events.
[[nodiscard]] double songSecondsAtTick(
    const SongIR& song,
    std::int64_t tick
);

} // namespace midi2spc
