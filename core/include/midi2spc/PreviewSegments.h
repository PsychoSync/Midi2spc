#pragma once

#include "midi2spc/BrrCodec.h"
#include "midi2spc/Compiler.h"
#include "midi2spc/SongIR.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace midi2spc {

// Limits for preview playback. A preview only has to sound like the song, so
// it may store samples below the export's 8 kHz floor before it falls back to
// placeholder BRR.
struct PreviewBudget {
    // BRR bytes the embedded samples of one piece may take before the piece is
    // split or placeholder BRR is used.
    std::size_t embeddedBrrBytes = 40'000;
    // Lowest stored rate a preview sample may use.
    int minStoredRate = 4'000;
};

// One compiled piece of a preview, in ticks of the source song.
struct PreviewSegment {
    std::int64_t startTick = 0;
    std::int64_t endTick = 0;
    std::vector<std::uint8_t> spc;
    // The piece's embedded samples were lowered to fit the budget.
    bool fittedSamples = false;
    // Every embedded sample of the piece was replaced by placeholder BRR.
    bool placeholder = false;
};

// BRR bytes of the embedded samples that the slice's notes reference.
[[nodiscard]] std::size_t referencedEmbeddedBrrBytes(const SongIR& slice);

// Lowers the stored rate of the embedded samples the slice plays, largest BRR
// first, until their BRR bytes are at most budgetBytes or each is at
// minStoredRate. Only the slice changes: the notes' block offsets follow the
// new block layout. Returns the referenced BRR bytes after lowering.
std::size_t fitEmbeddedSamplesToBudget(
    SongIR& slice,
    std::size_t budgetBytes,
    int minStoredRate
);

// Compiles the preview of a tick range. A piece that does not fit ARAM is
// tried with its embedded samples lowered to the budget, then split in halves,
// and at the smallest pieces the embedded samples become placeholder BRR.
// Throws std::runtime_error when a piece still does not fit.
[[nodiscard]] std::vector<PreviewSegment> compilePreviewSegments(
    const SongIR& song,
    std::int64_t startTick,
    std::int64_t endTick,
    const OptimizerConfig& config,
    std::shared_ptr<const SampleBank> bank,
    const PreviewBudget& budget = {}
);

} // namespace midi2spc
