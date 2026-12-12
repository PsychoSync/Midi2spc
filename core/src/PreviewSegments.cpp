#include "midi2spc/PreviewSegments.h"

#include "midi2spc/BrrCodec.h"
#include "midi2spc/EmbeddedSample.h"
#include "midi2spc/SongSplitter.h"
#include "midi2spc/TrackerSamplePipeline.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <stdexcept>
#include <string>

namespace midi2spc {
namespace {

constexpr int kBlockFrames = 16;
// Deepest split before the placeholder fallback.
constexpr int kMaxSplitDepth = 14;
// A lowering step keeps this fraction of the sample's rate.
constexpr double kLowerStep = 0.75;

std::vector<bool> referencedEntries(const SongIR& slice) {
    std::vector<bool> used(slice.embedded_samples.size(), false);
    for (const Track& track : slice.tracks) {
        for (const Note& note : track.notes) {
            const std::optional<EmbeddedPath> path =
                parseEmbeddedPath(note.bundled_sample_path);
            if (path && path->sample >= 0 &&
                static_cast<std::size_t>(path->sample) < used.size()) {
                used[static_cast<std::size_t>(path->sample)] = true;
            }
        }
    }
    return used;
}

std::size_t brrBytesOf(const EmbeddedSample& sample) {
    return BrrEncoder::encodedBytes(sample.pcm.size());
}

// Replaces entry `index` of the slice with the same sample at `rate`, and moves
// every block offset that points into it to the new block layout.
void lowerEntry(SongIR& slice, int index, int rate) {
    const tracker::LoweredEmbeddedSample lowered =
        tracker::lowerEmbeddedSampleRate(
            slice.embedded_samples[static_cast<std::size_t>(index)],
            rate
        );
    const int blocks =
        static_cast<int>(lowered.sample.pcm.size() / kBlockFrames);
    for (Track& track : slice.tracks) {
        for (Note& note : track.notes) {
            const std::optional<EmbeddedPath> path =
                parseEmbeddedPath(note.bundled_sample_path);
            if (!path || path->sample != index || path->block < 0) {
                continue;
            }
            // Block b starts at frame 16 * b of the old entry, which lands at
            // leadingPad + 16 * b * frameScale: block leadingPad / 16 + b * frameScale.
            const long mapped = std::lround(
                lowered.leadingPad / static_cast<double>(kBlockFrames) +
                path->block * lowered.frameScale
            );
            const int block = static_cast<int>(
                std::clamp<long>(mapped, 0, std::max(0, blocks - 1))
            );
            note.bundled_sample_path =
                formatEmbeddedPath(index, block, path->cents);
        }
    }
    slice.embedded_samples[static_cast<std::size_t>(index)] = lowered.sample;
}

struct Builder {
    const SongIR& song;
    const OptimizerConfig& source;
    const std::shared_ptr<const SampleBank>& bank;
    const PreviewBudget& budget;
    std::vector<PreviewSegment>& out;
};

void appendPiece(const Builder& builder, std::int64_t startTick, std::int64_t endTick, int depth) {
    if (endTick <= startTick) {
        return;
    }
    OptimizerConfig config = builder.source;
    config.splitIntoParts = false;
    config.isolatedPartStartTick = -1;
    config.isolatedPartEndTick = -1;
    config.enableSequenceCompression = true;
    config.enableDynamicVoiceAllocation = true;

    const SongSplitRange range{startTick, endTick, 0.0, 0.0, 0, 0};
    const SongIR slice = SongSplitter::slice(builder.song, range);
    std::size_t noteCount = 0;
    for (const Track& track : slice.tracks) {
        noteCount += track.notes.size();
    }
    if (noteCount == 0) {
        return;
    }
    SpcMetadata metadata;
    metadata.title = "Preview Segment";

    const CompilationResult whole =
        Compiler(builder.bank).compile(slice, config, metadata);
    if (whole.spc.validSpcImage) {
        builder.out.push_back({startTick, endTick, whole.spc.data, false, false});
        return;
    }

    // Tracker pieces first try their own samples at a lower rate. Only their
    // referenced samples count, so a piece that plays few samples keeps its
    // quality.
    if (slice.source_format != ir::SourceFormat::Midi &&
        referencedEmbeddedBrrBytes(slice) > builder.budget.embeddedBrrBytes) {
        SongIR fitted = slice;
        fitEmbeddedSamplesToBudget(
            fitted,
            builder.budget.embeddedBrrBytes,
            builder.budget.minStoredRate
        );
        const CompilationResult lowered =
            Compiler(builder.bank).compile(fitted, config, metadata);
        if (lowered.spc.validSpcImage) {
            builder.out.push_back({startTick, endTick, lowered.spc.data, true, false});
            return;
        }
    }

    if (depth >= kMaxSplitDepth ||
        endTick - startTick <=
            std::max<std::int64_t>(
                1,
                builder.song.ticks_per_quarter_note / 4
            )) {
        OptimizerConfig placeholderConfig = config;
        placeholderConfig.useUniversalPlaceholderBrr = true;
        const CompilationResult placeholder =
            Compiler(builder.bank).compile(slice, placeholderConfig, metadata);
        if (placeholder.spc.validSpcImage) {
            builder.out.push_back({startTick, endTick, placeholder.spc.data, false, true});
            return;
        }
        throw std::runtime_error(
            "A preview segment could not fit "
            "the 64 KB ARAM pool even after "
            "adaptive splitting and placeholder BRR"
        );
    }

    const std::int64_t middle = startTick + (endTick - startTick) / 2;
    appendPiece(builder, startTick, middle, depth + 1);
    appendPiece(builder, middle, endTick, depth + 1);
}

} // namespace

std::size_t referencedEmbeddedBrrBytes(const SongIR& slice) {
    const std::vector<bool> used = referencedEntries(slice);
    std::size_t total = 0;
    for (std::size_t index = 0; index < used.size(); ++index) {
        if (used[index]) {
            total += brrBytesOf(slice.embedded_samples[index]);
        }
    }
    return total;
}

std::size_t fitEmbeddedSamplesToBudget(
    SongIR& slice,
    std::size_t budgetBytes,
    int minStoredRate
) {
    for (;;) {
        const std::vector<bool> used = referencedEntries(slice);
        std::size_t total = 0;
        int largest = -1;
        std::size_t largestBytes = 0;
        for (std::size_t index = 0; index < used.size(); ++index) {
            if (!used[index]) {
                continue;
            }
            const EmbeddedSample& sample = slice.embedded_samples[index];
            const std::size_t bytes = brrBytesOf(sample);
            total += bytes;
            if (sample.sampleRate > minStoredRate && bytes > largestBytes) {
                largest = static_cast<int>(index);
                largestBytes = bytes;
            }
        }
        if (total <= budgetBytes || largest < 0) {
            return total;
        }
        const int current =
            slice.embedded_samples[static_cast<std::size_t>(largest)].sampleRate;
        const int next = std::max(
            minStoredRate,
            static_cast<int>(std::floor(current * kLowerStep))
        );
        lowerEntry(slice, largest, next);
    }
}

std::vector<PreviewSegment> compilePreviewSegments(
    const SongIR& song,
    std::int64_t startTick,
    std::int64_t endTick,
    const OptimizerConfig& config,
    std::shared_ptr<const SampleBank> bank,
    const PreviewBudget& budget
) {
    std::vector<PreviewSegment> out;
    const Builder builder{song, config, bank, budget, out};
    appendPiece(builder, startTick, endTick, 0);
    return out;
}

} // namespace midi2spc
