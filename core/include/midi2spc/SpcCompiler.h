#pragma once

#include "midi2spc/BrrCodec.h"
#include "midi2spc/EchoOptimizer.h"
#include "midi2spc/SongIR.h"
#include "midi2spc/VoiceAllocator.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace midi2spc {

struct AllocatedScore {
    SongIR song;
    std::vector<AllocatedVoice> allocations;
    std::vector<MergedSampleRecipe> recipes;
    HardwareEchoParameters echoParameters;
    AramBudget aramBudget;
};

struct SpcMetadata {
    std::string title;
    std::string game = "Midi2Spc";
    std::string artist = "midi2spc";
    std::string dumper = "midi2spc";
    std::string comment = "Compiled by midi2spc";
};

struct SpcSampleSummary {
    std::size_t index = 0;
    int sampleRate = 0;
    int basePitch = 0;
    // BRR tuning byte as signed 1/256 semitone.
    int fineTuning256 = 0;
    bool looped = false;
    std::size_t pcmFrames = 0;
    std::size_t brrBytes = 0;
    bool soundFontNative = false;
    // SoundFont voices that play this sample: the playback the S-DSP will
    // produce against the SF2 zone model, in cents (0 is exact).
    std::size_t soundFontVoices = 0;
    std::size_t soundFontDrumVoices = 0;
    double meanAbsCentsError = 0.0;
    double maxAbsCentsError = 0.0;
};

// The SoundFont sample an instrument row plays, for the sample table. The
// preset name is the full label, e.g. "Bank 0 · Program 0 · Acoustic Grand
// Piano", or "Percussion · Standard" for the drum preset. A row with several
// samples reports its longest one for the waveform, rate and loop.
struct SoundFontRowInfo {
    SoundFontRowPlan plan;
    std::string presetName;
    // The SoundFont sample the row's primary sample plays: its index in the
    // sample headers (-1 when unknown) and name. Automatic rows report the
    // sample their zones chose.
    int sampleIndex = -1;
    std::string sampleName;
    // Pitch shift of an assigned sample in cents; 0 for automatic rows.
    int shiftCents = 0;
    // BRR bytes of every sample the row uses, exact from the frame counts.
    std::size_t sampleBytes = 0;
    // True when every BRR sample the row encodes has its exact entry in the
    // SoundFont cache. Noise-only rows encode nothing and are never cached.
    // Always false without a cache directory.
    bool cached = false;
    int rootNote = 0;
    // Stored rate of the primary sample (the source rate for hardware noise,
    // which stores no PCM).
    int sampleRate = 0;
    bool loops = false;
    // Loop start and end in frames of the primary sample; -1 when it does not
    // loop.
    int loopStart = -1;
    int loopEnd = -1;
    // Peak amplitude (0..1) of the conditioned primary sample in equal time
    // buckets, or empty when the row has no sample.
    std::vector<float> waveform;
};

struct SpcCompilationResult {
    std::vector<std::uint8_t> data;
    AramBudget aramBudget;
    std::size_t sampleCount = 0;
    std::vector<SpcSampleSummary> sampleSummaries;
    // Per-row SoundFont sample information; empty without a SoundFont.
    std::vector<SoundFontRowInfo> soundFontRows;
    // Set when a conversion was cancelled; nothing else is valid then.
    bool cancelled = false;
    std::size_t driverBytes = 0;
    std::size_t sequenceBytes = 0;
    std::size_t rawSequenceBytes = 0;
    std::size_t sequenceSubroutines = 0;
    // True when the sequence is one stream per S-DSP voice.
    bool perVoiceSequence = false;
    std::size_t sequenceLoops = 0;
    // True when the lossless sequence did not fit and quantization and
    // controller thinning were applied.
    bool sequenceThinned = false;
    std::size_t inputNoteCount = 0;
    std::size_t emittedNoteOnCount = 0;
    std::map<int, std::size_t> emittedPitchCounts;
    // Gain applied to every note's volume so the simulated mix peaks at the
    // target, and the simulated peak after that gain (1.0 = full scale).
    double mixGain = 1.0;
    double mixPeakEstimate = 0.0;
    // S-DSP noise clock (FLG) and the number of samples using the noise
    // generator instead of BRR data.
    int noiseClock = 0;
    std::size_t hardwareNoiseSampleCount = 0;
    // SoundFont samples whose BRR came from the cache instead of an encode.
    std::size_t soundFontCacheHits = 0;
    // Allocated notes per track that play the S-DSP noise generator.
    std::map<int, std::size_t> hardwareNoiseNotesByTrack;
    bool validSpcImage = false;
    bool exceedsAramBudget = false;
    bool exceedsMaxSampleCount = false;
    std::vector<std::string> warnings;
    std::vector<std::string> blockers;
};

// Tracker songs: the allocation a controller event at `tick` on `track`
// belongs to. That is the latest-started voice on the track that covers the
// tick (start <= tick < end). Failing that, the latest voice started before
// the tick. Nothing when no voice on the track has started yet.
[[nodiscard]] std::optional<std::size_t> trackerControllerAllocation(
    const std::vector<AllocatedVoice>& allocations,
    int track,
    std::int64_t tick
);

class SpcCompiler {
public:
    explicit SpcCompiler(
        OptimizerConfig config = {},
        SampleBank sampleBank = {}
    );
    SpcCompiler(
        OptimizerConfig config,
        std::shared_ptr<const SampleBank> sampleBank
    );

    [[nodiscard]] SpcCompilationResult compile(
        const AllocatedScore& score,
        const SpcMetadata& metadata = {}
    ) const;

private:
    OptimizerConfig config_;
    std::shared_ptr<const SampleBank> sampleBank_;
};

} // namespace midi2spc
