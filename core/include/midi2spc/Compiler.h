#pragma once

#include "midi2spc/SpcCompiler.h"
#include "midi2spc/VoiceAllocator.h"
#include "midi2spc/ChannelPacker.h"
#include "midi2spc/EchoOptimizer.h"
#include "midi2spc/DrumDetector.h"
#include "midi2spc/DrumBaker.h"

#include <cstddef>
#include <memory>

namespace midi2spc {

struct CompilationResult {
    SongIR sourceSong;
    SongIR optimizedSong;
    PolyphonyStats originalPolyphony;
    PolyphonyStats compactedPolyphony;
    std::vector<MergedSampleRecipe> mergedSamples;
    EchoOptimizationResult echo;
    ChannelPackingResult channelPacking;
    VoiceAllocationResult voiceAllocation;
    SpcCompilationResult spc;
    bool exceedsAramBudget = false;
    bool exceedsMaxSampleCount = false;
    bool canExportSpc = false;
    std::vector<std::string> validationWarnings;
    std::vector<std::string> blockerReasons;
    double chordMergeMilliseconds = 0.0;
    double echoOptimizationMilliseconds = 0.0;
    double channelPackingMilliseconds = 0.0;
    double voiceAllocationMilliseconds = 0.0;
    double spcCompilationMilliseconds = 0.0;
    std::vector<DrumKitPieceUsage> drumKit;
    DrumBakeReport drumBaking;
    struct SplitPart {
        int index = 0;
        std::int64_t startTick = 0;
        std::int64_t endTick = 0;
        double startSeconds = 0.0;
        double endSeconds = 0.0;
        int startBar = 0;
        int endBar = 0;
        AramBudget aramBudget;
        std::size_t sampleCount = 0;
        bool canExportSpc = false;
        SpcCompilationResult spc;
    };
    std::vector<SplitPart> splitParts;
};

[[nodiscard]] std::vector<std::string>
trackMergeConflictWarnings(
    const SongIR& song,
    const std::vector<int>& trackIndices
);

class Compiler {
public:
    explicit Compiler(SampleBank sampleBank = {});
    explicit Compiler(
        std::shared_ptr<const SampleBank> sampleBank
    );

    [[nodiscard]] CompilationResult compile(
        const SongIR& song,
        const OptimizerConfig& config
    ) const;

    [[nodiscard]] CompilationResult compile(
        const SongIR& song,
        const OptimizerConfig& config,
        const SpcMetadata& metadata
    ) const;

private:
    std::shared_ptr<const SampleBank> sampleBank_;
};

} // namespace midi2spc
