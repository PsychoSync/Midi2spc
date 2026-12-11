#pragma once

#include "midi2spc/SongIR.h"
#include "midi2spc/TrackerLoader.h"

#include <cstddef>
#include <set>

namespace midi2spc::tracker {

struct TrackerEchoOptions {
    // Delay range, in rows of the module's speed.
    int minLagRows = 2;
    int maxLagRows = 6;
    // Share of the echo channel's notes that must repeat the source channel
    // at the same lag, and the fewest such notes.
    double minMatchFraction = 0.75;
    std::size_t minMatchedNotes = 4;
    // Echo volume relative to the source (median over matched notes).
    double minLevelRatio = 0.15;
    double maxLevelRatio = 0.75;
};

struct TrackerEchoDetection {
    TrackerEchoHint hint;
    // Pattern channels whose notes lose their echo copy.
    std::set<int> echoChannels;
    // Pattern channels that send their notes through the S-DSP echo.
    std::set<int> sendChannels;
};

// Finds echo channels: a channel that repeats another channel's notes (same
// key and sample) a few rows later at a lower volume. Each echo channel's note
// content is removed from the module (its flow effects stay, so the timing
// does not change), and its source channel is marked for the S-DSP echo.
// Only the most-matched echo per source is taken; one echo delay is programmed
// for the song.
[[nodiscard]] TrackerEchoDetection detectTrackerEchoChannels(
    TrackerModule& module,
    const TrackerEchoOptions& options = {}
);

} // namespace midi2spc::tracker
