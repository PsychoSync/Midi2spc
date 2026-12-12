#pragma once

#include "midi2spc/EmbeddedSample.h"
#include "midi2spc/TrackerLoader.h"
#include "midi2spc/TrackerUnroller.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace midi2spc::tracker {

struct SamplePipelineOptions {
    // The highest rate a sample is stored at. The S-DSP reads 32 kHz x pitch.
    int maxStoredRate = 32'000;
    // Largest-first budget, in BRR bytes. When above zero, each entry is stored
    // at no more than the rate whose BRR size is this, so the largest entries
    // lose rate first and small ones (drums, plucks) keep theirs. Zero leaves
    // one rate cap for every entry.
    std::size_t brrByteLevel = 0;
    // The lowest stored rate, for the budget and for band limiting. Entries
    // are never downsampled below it, except where the S-DSP pitch ceiling
    // forces a lower rate.
    int minBudgetRate = 8'000;
};

// How one tracker sample is played from its entry.
struct SampleSlot {
    // Index into TrackerSamplePlan::entries; -1 when no pattern plays it.
    int entry = -1;
    // Tuning of this sample relative to the entry's stored rate at key 60.
    // The entry's own fineCents (loop stretch) is added on top.
    double cents = 0.0;
    // Silence added in front of the entry for loop alignment.
    int leadingPadFrames = 0;
    // Source frames to entry frames: downsampling times loop stretch.
    double frameScale = 1.0;
    // Highest MIDI key that patterns play this sample at, or -1.
    int playedKeyMax = -1;
};

// A 9xx sample offset mapped onto a BRR block of its entry.
struct OffsetAlias {
    int entry = -1;
    int block = 0;
    std::string path;   // embedded:<entry>@<block>[:cents]
};

struct SamplePlanStats {
    std::size_t usedSamples = 0;        // samples some pattern plays
    std::size_t uniqueSamples = 0;      // distinct PCM and loop (entries)
    std::size_t pingPongUnrolled = 0;   // ping-pong loops made forward
    std::size_t downsampled = 0;        // entries stored below their source rate
    std::size_t rawBytes = 0;           // 16-bit PCM bytes of the used samples
    std::size_t brrBytes = 0;           // BRR bytes the entries will take
    std::size_t offsetAliases = 0;      // 9xx offsets with a block alias
    std::size_t offsetsPastEnd = 0;     // 9xx offsets beyond the sample
    // Entries whose peak playback exceeds the S-DSP pitch ceiling even at the
    // lowest stored rate, so the note plays sharp of its written pitch.
    std::size_t pitchCeilingEntries = 0;
    // Entries scaled down so their pre-emphasized peak fits the BRR encoder.
    std::size_t headroomScaledEntries = 0;
    // The lowest rate cap any entry was given. Equals the configured maximum
    // unless the largest-first budget lowered some entries.
    int lowestRateCap = 32'000;
};

struct TrackerSamplePlan {
    // Becomes SongIR::embedded_samples.
    std::vector<EmbeddedSample> entries;
    // One per ir::Song::samples index.
    std::vector<SampleSlot> slots;
    // Keyed by (sample index, 9xx offset byte).
    std::map<std::pair<int, int>, OffsetAlias> offsetAliases;
    SamplePlanStats stats;

    // The path that plays sample `sample` from its start, or nullopt when no
    // pattern uses it.
    [[nodiscard]] std::optional<std::string> samplePath(int sample) const;
    // The path for a 9xx offset on `sample`: its block alias when one exists,
    // otherwise the sample path. Nullopt when the sample is unused.
    [[nodiscard]] std::optional<std::string> offsetPath(
        int sample,
        int offsetByte
    ) const;
};

// Conditions the module's samples for the BRR encoder. Identical samples
// (raw PCM and loop) share one entry. Ping-pong loops become forward loops.
// Forward loops start and end on 16-frame blocks, and downsampling stores
// each sample no higher than the playback it needs. `usage` is what the
// unrolled song plays: its played keys and 9xx offsets.
[[nodiscard]] TrackerSamplePlan buildTrackerSamplePlan(
    const TrackerModule& module,
    const PlayedUsage& usage,
    const SamplePipelineOptions& options = {}
);

// Same as above, unrolling the module to get its usage.
[[nodiscard]] TrackerSamplePlan buildTrackerSamplePlan(
    const TrackerModule& module,
    const SamplePipelineOptions& options = {}
);

// An already-conditioned sample stored at a lower rate. A frame x of the input
// lands at leadingPad + x * frameScale in `sample`, so a block b of the input
// (frame 16 * b) lands in block round((leadingPad + 16 * b * frameScale) / 16).
struct LoweredEmbeddedSample {
    EmbeddedSample sample;
    int leadingPad = 0;
    double frameScale = 1.0;
};

// Resamples a stored sample to `storedRate`, keeping its duration, its root
// key and its pitch. The loop is realigned to whole blocks as the plan does
// for source samples, and the stretch goes into the sample's fineCents.
[[nodiscard]] LoweredEmbeddedSample lowerEmbeddedSampleRate(
    const EmbeddedSample& source,
    int storedRate
);

} // namespace midi2spc::tracker
