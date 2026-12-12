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

// One compiled piece of a preview, in ticks of the source song. The piece is
// rendered from renderStart to renderEnd, which reach a little past its window
// on both sides, so a note that spans a boundary is already sounding when the
// window starts and is cut only in the discarded margin. Keep only the window
// (see previewKeepWindow).
struct PreviewSegment {
    std::int64_t startTick = 0;
    std::int64_t endTick = 0;
    std::int64_t renderStartTick = 0;
    std::int64_t renderEndTick = 0;
    // The same ticks in seconds of the song's tempo map.
    double startSeconds = 0.0;
    double endSeconds = 0.0;
    double renderStartSeconds = 0.0;
    double renderEndSeconds = 0.0;
    std::vector<std::uint8_t> spc;
    // The piece's embedded samples were lowered to fit the budget.
    bool fittedSamples = false;
    // Every embedded sample of the piece was replaced by placeholder BRR.
    bool placeholder = false;
    // The window has no sounding notes. Its spc is empty, and it renders as
    // silence, so the preview keeps the song's timing.
    bool silent = false;
};

// Where the kept window sits in the rendered audio of a piece, in stereo frames.
struct PreviewKeepWindow {
    std::size_t offsetFrames = 0;
    std::size_t frames = 0;
};

// The window of a piece's rendered audio (which runs from renderStartSeconds to
// renderEndSeconds) that belongs to the piece.
[[nodiscard]] PreviewKeepWindow previewKeepWindow(
    const PreviewSegment& segment,
    int sampleRate
);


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
