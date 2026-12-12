#pragma once

#include "midi2spc/Compiler.h"
#include "midi2spc/SongIR.h"
#include "midi2spc/TrackerLoader.h"

#include <cstddef>
#include <string>
#include <vector>

namespace midi2spc {

// What a tracker conversion produced, for the conversion report. Sizes are
// for the final image, whether it fit or not.
struct TrackerConversionReport {
    // Voices. Virtual channels are the song's channel slots: one per pattern
    // channel, plus one per NNA tail. Peak simultaneous notes is compared with
    // the physical S-DSP voices.
    std::size_t patternChannels = 0;
    std::size_t virtualChannels = 0;
    int peakSimultaneousNotes = 0;
    int physicalVoices = 8;
    std::size_t voiceSteals = 0;
    std::size_t soundingNotesCut = 0;
    std::size_t echoChannelsConsolidated = 0;
    // Echo channels the echo build would have consolidated, when the build
    // without echo was kept because the echo build was larger or overflowed.
    std::size_t echoChannelsReverted = 0;
    // Notes placed on a voice, out of the notes in the song; and the notes
    // the allocator dropped because no voice was free.
    std::size_t notesAllocated = 0;
    std::size_t notesInput = 0;
    std::size_t notesDropped = 0;

    // ARAM, from the final image.
    AramBudget budget;
    // Sequence bytes before compaction, and after the compaction that was kept.
    std::size_t rawSequenceBytes = 0;
    std::size_t sequenceBytes = 0;
    std::size_t sequenceSubroutines = 0;
    // The lossless sequence did not fit, so quantization and controller
    // thinning were applied.
    bool sequenceThinned = false;
    // One stream per S-DSP voice rather than one shared stream.
    bool perVoiceSequence = false;

    // Samples. Raw PCM is the used samples' 16-bit data before conditioning.
    std::size_t rawPcmBytes = 0;
    // BRR bytes with every entry stored at up to 32 kHz, and in the final image.
    std::size_t brrBytesAtFullRate = 0;
    std::size_t brrBytes = 0;
    std::size_t sampleEntries = 0;
    std::size_t downsampledEntries = 0;
    // Entries scaled down so their pre-emphasized peak fits the BRR encoder.
    std::size_t headroomScaledEntries = 0;
    // Lowest rate cap the largest-first budget gave an entry (32 kHz when no
    // entry was lowered), and whether the fit lowered any entry.
    int sampleRateCap = 32'000;
    bool sampleRateReduced = false;
    // Compile attempts made to fit the image.
    std::size_t fitAttempts = 0;

    // Approximations and unsupported effects.
    // Each line names an effect and the rows that used it.
    std::vector<std::string> unsupportedEffects;
    // Entries whose peak playback still passes the S-DSP pitch ceiling at the
    // lowest rate. Those notes play sharp of their written pitch.
    std::size_t pitchCeilingEntries = 0;
    double maxPitchCents = 0.0;
    bool loopDetected = false;
    bool hitTickLimit = false;
    bool noPlayableOrder = false;
};

struct TrackerCompileResult {
    SongIR song;
    CompilationResult compilation;
    TrackerConversionReport report;
};

// Converts a loaded module to an SPC image. Echo detection (when
// config.detectEchoChannels is set), unrolling, sample planning and compiling
// run once. When the image overflows 64 KB of ARAM, the stored sample rate
// is lowered in steps, down to a floor of 8 kHz, until the BRR pool fits in
// the space the sequence and driver leave. Sample rates are never lowered
// without a need, and loops stay 16-sample aligned at every step. If the
// module still does not fit, the result carries the exact overflow. The
// module is taken by value because echo detection edits its pattern data.
[[nodiscard]] TrackerCompileResult compileTrackerModule(
    tracker::TrackerModule module,
    const OptimizerConfig& config
);

// Loads a .mod, .s3m, .xm or .it file and converts it with compileTrackerModule.
[[nodiscard]] TrackerCompileResult compileTrackerFile(
    const std::string& path,
    const OptimizerConfig& config
);

} // namespace midi2spc
