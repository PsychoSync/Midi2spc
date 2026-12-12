#include "midi2spc/TrackerCompile.h"

#include "midi2spc/IrLowering.h"
#include "midi2spc/TrackerEchoDetector.h"
#include "midi2spc/TrackerSamplePipeline.h"
#include "midi2spc/TrackerUnroller.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

namespace midi2spc {
namespace {

constexpr int kFullRate = 32'000;
constexpr std::size_t kMaxFitAttempts = 6;

// What does not depend on the sample rate: the module's unrolled playback and
// echo detection. Each budget step only re-plans the samples.
struct Prepared {
    tracker::TrackerEchoDetection echo;
    tracker::UnrolledTracker unrolled;
};

struct Compiled {
    SongIR song;
    tracker::TrackerSamplePlan plan;
    CompilationResult compilation;
    // Largest-first budget in BRR bytes (0 = every entry at its full rate).
    std::size_t budgetLevel = 0;
};

Prepared prepare(tracker::TrackerModule& module, const OptimizerConfig& config) {
    Prepared prepared;
    tracker::UnrollOptions options;
    if (config.detectEchoChannels) {
        prepared.echo = tracker::detectTrackerEchoChannels(module);
        options.echoSendChannels = prepared.echo.sendChannels;
    }
    prepared.unrolled = tracker::unrollTracker(module, options);
    return prepared;
}

tracker::SamplePipelineOptions budgetOptions(std::size_t budgetLevel, int floorHz) {
    tracker::SamplePipelineOptions options;
    options.maxStoredRate = kFullRate;
    options.brrByteLevel = budgetLevel;
    options.minBudgetRate = floorHz;
    return options;
}

Compiled compileAt(
    const tracker::TrackerModule& module,
    const Prepared& prepared,
    const OptimizerConfig& config,
    std::size_t budgetLevel
) {
    Compiled out;
    out.budgetLevel = budgetLevel;
    out.plan = tracker::buildTrackerSamplePlan(
        module,
        prepared.unrolled.usage,
        budgetOptions(
            budgetLevel,
            trackerSampleFloorHz(config.trackerSampleDownsampling)
        )
    );
    out.song = ir::toSongIR(prepared.unrolled.song, out.plan);
    out.song.echo_hint = prepared.echo.hint;
    out.compilation = Compiler().compile(out.song, config);
    return out;
}

// The largest-first budget whose BRR pool fits in `target` bytes. Every entry
// keeps its rate until the budget reaches its size, so large entries lose rate
// first. The result is at least 1, which holds every entry at the floor.
// Planning is cheap next to compiling, so this searches the plans.
std::size_t largestFittingLevel(
    const tracker::TrackerModule& module,
    const tracker::PlayedUsage& usage,
    std::size_t target,
    std::size_t fullRateBrr,
    int floorHz
) {
    const auto brrAt = [&](std::size_t level) {
        return tracker::buildTrackerSamplePlan(module, usage, budgetOptions(level, floorHz))
            .stats.brrBytes;
    };
    std::size_t low = 1;
    std::size_t high = std::max<std::size_t>(fullRateBrr, 1);
    if (brrAt(low) > target) {
        return low;
    }
    while (low < high) {
        const std::size_t mid = low + (high - low + 1) / 2;
        if (brrAt(mid) <= target) {
            low = mid;
        } else {
            high = mid - 1;
        }
    }
    return low;
}

// Names for the libxmp effect codes the unroller does not model. Other codes
// are shown in hex, and E-effects by their high nibble.
std::string describeEffect(int code) {
    constexpr const char* kHex = "0123456789ABCDEF";
    if (code >= 0x100) {
        return std::string("E") + kHex[code & 0xF] + "x";
    }
    switch (code) {
        case 0x1B: return "Qxy (multi retrigger)";
        case 0x1D: return "Ixy (tremor)";
        case 0x21: return "Xxy (extra fine portamento)";
        case 0x84: return "Zxx (filter cutoff)";
        case 0x85: return "Zxx (filter resonance)";
        case 0x8A:
        case 0x8B: return "Yxy (panbrello)";
        default: break;
    }
    return std::string("effect 0x") + kHex[(code >> 4) & 0xF] + kHex[code & 0xF];
}

TrackerConversionReport buildReport(
    const tracker::TrackerModule& module,
    const Prepared& prepared,
    const Compiled& final,
    std::size_t attempts,
    std::size_t fullRateBrr
) {
    TrackerConversionReport report;
    const SpcCompilationResult& spc = final.compilation.spc;
    report.patternChannels =
        static_cast<std::size_t>(std::max(module.channelCount, 0));
    report.virtualChannels = prepared.unrolled.song.channels.size();
    report.peakSimultaneousNotes =
        final.compilation.originalPolyphony.max_simultaneous_notes;
    report.voiceSteals = final.compilation.voiceAllocation.totalVoiceSteals;
    report.soundingNotesCut =
        final.compilation.voiceAllocation.soundingNoteCutCount;
    report.echoChannelsConsolidated = final.song.echo_hint.links.size();
    report.notesAllocated =
        final.compilation.voiceAllocation.allocatedNoteCount;
    report.notesInput = final.compilation.voiceAllocation.inputNoteCount;
    report.notesDropped = final.compilation.voiceAllocation.droppedNoteCount;

    report.budget = spc.aramBudget;
    report.rawSequenceBytes = spc.rawSequenceBytes;
    report.sequenceBytes = spc.sequenceBytes;
    report.sequenceSubroutines = spc.sequenceSubroutines;
    report.sequenceThinned = spc.sequenceThinned;
    report.perVoiceSequence = spc.perVoiceSequence;

    report.rawPcmBytes = final.plan.stats.rawBytes;
    report.brrBytesAtFullRate = fullRateBrr;
    report.brrBytes = final.plan.stats.brrBytes;
    report.sampleEntries = final.plan.entries.size();
    report.downsampledEntries = final.plan.stats.downsampled;
    report.headroomScaledEntries = final.plan.stats.headroomScaledEntries;
    report.sampleRateCap = final.plan.stats.lowestRateCap;
    report.sampleRateReduced = report.brrBytes < fullRateBrr;
    report.fitAttempts = attempts;

    report.pitchCeilingEntries = final.plan.stats.pitchCeilingEntries;
    report.maxPitchCents = prepared.unrolled.stats.maxPitchCents;
    report.loopDetected = prepared.unrolled.stats.loopDetected;
    report.hitTickLimit = prepared.unrolled.stats.hitTickLimit;
    report.noPlayableOrder = prepared.unrolled.stats.noPlayableOrder;
    for (const auto& [code, rows] : prepared.unrolled.stats.unsupportedEffects) {
        report.unsupportedEffects.push_back(
            describeEffect(code) + ": " + std::to_string(rows) + " rows"
        );
    }
    return report;
}

} // namespace

namespace {

// Fits one module to 64 KB: plans and compiles it, lowering the sample budget
// until the image fits or the floor is reached.
TrackerCompileResult fitModule(
    tracker::TrackerModule module,
    const OptimizerConfig& config
) {
    const Prepared prepared = prepare(module, config);
    Compiled current = compileAt(module, prepared, config, 0);
    const std::size_t fullRateBrr = current.plan.stats.brrBytes;
    std::size_t attempts = 1;
    // Off never lowers a sample's rate to fit, so the full-rate image is the
    // result even when it overflows, and the report says so.
    const int floorHz = trackerSampleFloorHz(config.trackerSampleDownsampling);
    const bool mayDownsample = floorHz < kFullRate;

    // Sequence, driver, echo and directory bytes do not depend on the sample
    // rate, so the BRR pool is the only part a lower rate can shrink.
    while (mayDownsample &&
           !current.compilation.canExportSpc &&
           attempts < kMaxFitAttempts) {
        const AramBudget& budget = current.compilation.spc.aramBudget;
        const std::size_t fixed = budget.used() - budget.brr_sample_pool;
        // Each sample can add up to one block of alignment and its directory
        // entry, so the target keeps that margin.
        const std::size_t slack = 64 + 16 * current.plan.entries.size();
        if (fixed + slack >= AramBudget::capacity) {
            break;
        }
        const std::size_t target = AramBudget::capacity - fixed - slack;

        // The first retry takes the budget that fits the pool. Later retries
        // tighten it by 5% each, until it reaches the floor.
        const std::size_t level = attempts == 1
            ? largestFittingLevel(module, prepared.unrolled.usage, target, fullRateBrr, floorHz)
            : current.budgetLevel * 17 / 20;
        if (attempts > 1 && (level < 1 || level >= current.budgetLevel)) {
            break;
        }
        current = compileAt(module, prepared, config, level);
        ++attempts;
    }

    TrackerCompileResult result;
    result.report = buildReport(module, prepared, current, attempts, fullRateBrr);
    result.song = std::move(current.song);
    result.compilation = std::move(current.compilation);
    return result;
}

// The echo build is kept when it fits where the plain build does not, or when
// it fits no larger than the plain build.
bool echoKeepsFootprint(
    const TrackerCompileResult& echoed,
    const TrackerCompileResult& plain
) {
    const bool echoFits = echoed.compilation.canExportSpc;
    const bool plainFits = plain.compilation.canExportSpc;
    if (echoFits != plainFits) {
        return echoFits;
    }
    return echoed.compilation.spc.aramBudget.used() <=
           plain.compilation.spc.aramBudget.used();
}

} // namespace

TrackerCompileResult compileTrackerModule(
    tracker::TrackerModule module,
    const OptimizerConfig& config
) {
    if (!config.detectEchoChannels) {
        return fitModule(std::move(module), config);
    }
    // Echo detection edits the pattern data, so the plain build starts from a
    // copy taken before it.
    tracker::TrackerModule plainModule = module;
    TrackerCompileResult echoed = fitModule(std::move(module), config);
    if (echoed.report.echoChannelsConsolidated == 0) {
        return echoed;
    }
    OptimizerConfig plainConfig = config;
    plainConfig.detectEchoChannels = false;
    TrackerCompileResult plain = fitModule(std::move(plainModule), plainConfig);
    if (echoKeepsFootprint(echoed, plain)) {
        return echoed;
    }
    plain.report.echoChannelsReverted = echoed.report.echoChannelsConsolidated;
    return plain;
}

TrackerCompileResult compileTrackerFile(
    const std::string& path,
    const OptimizerConfig& config
) {
    return compileTrackerModule(tracker::loadTrackerModule(path), config);
}

} // namespace midi2spc
