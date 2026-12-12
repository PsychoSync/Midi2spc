#include "midi2spc/TrackerSamplePipeline.h"

#include "midi2spc/BrrCodec.h"
#include "midi2spc/SampleConditioning.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <unordered_map>

namespace midi2spc::tracker {
namespace {

constexpr int kBlockFrames = 16;
constexpr int kMiddleKey = 60;
// S-DSP pitch register: 0x1000 plays at the stored rate, and 0x3FFF is the
// highest value it accepts.
constexpr double kPitchUnit = 4'096.0;
constexpr double kPitchLimit = 16'383.0;
constexpr double kReferenceRate = 32'000.0;
// Pre-emphasized peaks above this scale down before BRR encoding, which
// clips at 32767.
constexpr double kEncoderPeakLimit = 30'000.0;
// Stored rates below this are not worth the audible loss.
constexpr int kMinStoredRate = 1'000;

// The usage comes from the unrolled playback, which includes pitch envelopes,
// arpeggios and vibrato, so sample rates match what the song reaches.
std::uint64_t hashSample(const ir::Sample& sample) {
    std::uint64_t hash = 1'469'598'103'934'665'603ULL;
    const auto mix = [&hash](std::uint64_t value) {
        hash ^= value;
        hash *= 1'099'511'628'211ULL;
    };
    for (const std::int16_t value : sample.pcm) {
        mix(static_cast<std::uint16_t>(value));
    }
    mix(sample.pcm.size());
    mix(static_cast<std::uint64_t>(sample.loop));
    mix(sample.loopStart);
    mix(sample.loopEnd);
    return hash;
}

bool sameContent(const ir::Sample& left, const ir::Sample& right) {
    return left.loop == right.loop &&
           left.loopStart == right.loopStart &&
           left.loopEnd == right.loopEnd &&
           left.pcm == right.pcm;
}

// Whether the loop is a usable forward or ping-pong loop of the source.
bool hasUsableLoop(const ir::Sample& sample) {
    return sample.loop != ir::LoopMode::None &&
           sample.loopEnd > sample.loopStart &&
           sample.loopEnd <= sample.pcm.size();
}

struct Conditioned {
    EmbeddedSample entry;
    int pad = 0;
    double stretch = 1.0;
    double frameScale = 1.0;
    // Peak playback still above the S-DSP pitch ceiling at the lowest rate.
    bool pitchClamped = false;
    // The entry was scaled down so its pre-emphasized peak fits the BRR
    // encoder's 16-bit range.
    bool headroomScaled = false;
};

// Resamples to `stored`, then stretches the loop to a whole number of blocks.
// `data` is the source after ping-pong unrolling. `loopStart` and `loopEnd`
// index it, with loopEnd == data.size() for a loop.
Conditioned buildEntry(
    const std::vector<std::int16_t>& data,
    std::uint32_t loopStart,
    std::uint32_t loopEnd,
    bool looped,
    int sourceRate,
    int stored
) {
    Conditioned out;
    const double downScale =
        static_cast<double>(stored) / static_cast<double>(sourceRate);
    std::vector<std::int16_t> pcm = data;
    std::uint32_t start = loopStart;
    std::uint32_t end = loopEnd;
    if (stored < sourceRate) {
        pcm = resampleLowpass(pcm, sourceRate, stored);
        // Resampling keeps the duration. Source index x is at x * downScale.
        start = static_cast<std::uint32_t>(
            std::llround(static_cast<double>(loopStart) * downScale)
        );
        end = static_cast<std::uint32_t>(pcm.size());
    }
    out.entry.sampleRate = stored;
    out.entry.rootKey = kMiddleKey;
    out.frameScale = downScale;

    const std::uint32_t loopLength =
        looped && end > start ? end - start : 0;
    if (loopLength == 0) {
        // One-shot: pad the end to whole blocks with silence.
        while (pcm.size() % kBlockFrames != 0) {
            pcm.push_back(0);
        }
        out.entry.pcm = std::move(pcm);
        out.entry.loop = false;
        out.entry.oneShot = true;
        return out;
    }

    // The loop spans a whole number of blocks: the nearest multiple of 16,
    // at least one block. The whole sample stretches by the same factor.
    const auto aligned = std::max<std::uint32_t>(
        kBlockFrames,
        ((loopLength + kBlockFrames / 2) / kBlockFrames) * kBlockFrames
    );
    out.stretch = static_cast<double>(aligned) / loopLength;
    if (aligned != loopLength) {
        pcm = resampleLowpass(
            pcm,
            static_cast<int>(loopLength),
            static_cast<int>(aligned)
        );
    }
    const auto mapIndex = [&](std::uint32_t index) {
        return static_cast<std::uint64_t>(
            std::llround(static_cast<double>(index) * out.stretch)
        );
    };
    const std::uint64_t preLoop = mapIndex(start);
    out.pad = static_cast<int>((kBlockFrames - preLoop % kBlockFrames) %
                               kBlockFrames);
    const auto frameAt = [&](std::uint64_t index) {
        return pcm.empty()
            ? std::int16_t{0}
            : pcm[std::min<std::uint64_t>(index, pcm.size() - 1)];
    };

    std::vector<std::int16_t> result(static_cast<std::size_t>(out.pad), 0);
    for (std::uint64_t index = 0; index < preLoop; ++index) {
        result.push_back(frameAt(index));
    }
    for (std::uint64_t index = 0; index < aligned; ++index) {
        result.push_back(frameAt(preLoop + index));
    }

    out.entry.pcm = std::move(result);
    out.entry.loop = true;
    out.entry.oneShot = false;
    out.entry.loopStart = static_cast<std::uint32_t>(out.pad + preLoop);
    out.entry.loopEnd = static_cast<std::uint32_t>(out.entry.pcm.size());
    out.entry.fineCents = 1200.0 * std::log2(out.stretch);
    out.frameScale = downScale * out.stretch;
    return out;
}

// Highest S-DSP pitch value an entry needs when played at `peakRatio`.
double peakPitchWord(int stored, double peakRatio, double stretch) {
    return kPitchUnit * (static_cast<double>(stored) / kReferenceRate) *
           peakRatio * stretch;
}

// Conditions one group of identical samples. The stored rate is the lowest
// that keeps the played band audible, and it is lowered further when the peak
// playback would pass the S-DSP pitch limit.
Conditioned conditionGroup(
    const ir::Sample& representative,
    int sourceRate,
    double peakRatio,
    int maxRate,
    int minRate
) {
    const bool looped = hasUsableLoop(representative);
    std::vector<std::int16_t> data;
    std::uint32_t loopStart = 0;
    std::uint32_t loopEnd = 0;
    if (looped) {
        // Frames past the loop end never play, so they are dropped.
        data.assign(
            representative.pcm.begin(),
            representative.pcm.begin() + representative.loopEnd
        );
        loopStart = representative.loopStart;
        if (representative.loop == ir::LoopMode::PingPong) {
            // Forward cycle: the loop, then its interior reversed. Frames
            // loopEnd-2 down to loopStart+1, so neither turnaround frame is
            // doubled.
            for (std::int64_t index =
                     static_cast<std::int64_t>(representative.loopEnd) - 2;
                 index > static_cast<std::int64_t>(representative.loopStart);
                 --index) {
                data.push_back(representative.pcm[index]);
            }
        }
        loopEnd = static_cast<std::uint32_t>(data.size());
    } else {
        data = representative.pcm;
    }

    int stored = requiredSampleRate(sourceRate, peakRatio, maxRate, minRate);
    Conditioned out;
    for (int attempt = 0; attempt < 4; ++attempt) {
        out = buildEntry(data, loopStart, loopEnd, looped, sourceRate, stored);
        const double peak = peakPitchWord(stored, peakRatio, out.stretch);
        if (peak <= kPitchLimit || stored <= kMinStoredRate) {
            break;
        }
        stored = std::max(
            kMinStoredRate,
            static_cast<int>(std::floor(stored * kPitchLimit / peak))
        );
    }
    out.pitchClamped =
        peakPitchWord(stored, peakRatio, out.stretch) > kPitchLimit;

    // BRR encoding runs the Gaussian pre-emphasis, which can raise a
    // full-scale peak past 16 bits and clip it. The whole entry scales by one
    // factor, so its loop and its level stay consistent.
    const double emphasized =
        BrrEncoder::gaussianPreEmphasisPeak(out.entry.pcm);
    if (emphasized > kEncoderPeakLimit) {
        const double gain = kEncoderPeakLimit / emphasized;
        for (std::int16_t& value : out.entry.pcm) {
            value = static_cast<std::int16_t>(
                std::lround(static_cast<double>(value) * gain)
            );
        }
        out.headroomScaled = true;
    }
    return out;
}

} // namespace

LoweredEmbeddedSample lowerEmbeddedSampleRate(
    const EmbeddedSample& source,
    int storedRate
) {
    const bool looped =
        source.loop && source.loopEnd > source.loopStart &&
        source.loopEnd <= source.pcm.size();
    const Conditioned built = buildEntry(
        source.pcm,
        looped ? source.loopStart : 0,
        looped ? static_cast<std::uint32_t>(source.pcm.size()) : 0,
        looped,
        source.sampleRate,
        storedRate
    );
    LoweredEmbeddedSample out;
    out.sample = source;
    out.sample.pcm = built.entry.pcm;
    out.sample.sampleRate = built.entry.sampleRate;
    out.sample.loop = built.entry.loop;
    out.sample.oneShot = built.entry.oneShot;
    out.sample.loopStart = built.entry.loopStart;
    out.sample.loopEnd = built.entry.loopEnd;
    out.sample.fineCents = source.fineCents + built.entry.fineCents;
    out.leadingPad = built.pad;
    out.frameScale = built.frameScale;
    return out;
}

std::optional<std::string> TrackerSamplePlan::samplePath(int sample) const {
    if (sample < 0 || sample >= static_cast<int>(slots.size()) ||
        slots[sample].entry < 0) {
        return std::nullopt;
    }
    return formatEmbeddedPath(slots[sample].entry, -1, slots[sample].cents);
}

std::optional<std::string> TrackerSamplePlan::offsetPath(
    int sample,
    int offsetByte
) const {
    if (offsetByte == 0) {
        return samplePath(sample);
    }
    const auto alias = offsetAliases.find({sample, offsetByte});
    if (alias == offsetAliases.end()) {
        return std::nullopt;
    }
    return alias->second.path;
}

TrackerSamplePlan buildTrackerSamplePlan(
    const TrackerModule& module,
    const PlayedUsage& usage,
    const SamplePipelineOptions& options
) {
    const ir::Song& song = module.song;
    TrackerSamplePlan plan;
    plan.slots.assign(song.samples.size(), SampleSlot{});

    // Group used samples by content. Equal hashes are confirmed by comparing
    // the content, so a collision never merges two samples.
    std::vector<std::vector<int>> groups;
    std::unordered_map<std::uint64_t, std::vector<std::size_t>> buckets;
    for (int index = 0; index < static_cast<int>(song.samples.size());
         ++index) {
        const ir::Sample& sample = song.samples[index];
        if (usage.maxKey[index] < 0 || sample.pcm.empty()) {
            continue;
        }
        ++plan.stats.usedSamples;
        plan.stats.rawBytes += sample.pcm.size() * sizeof(std::int16_t);
        std::vector<std::size_t>& candidates = buckets[hashSample(sample)];
        bool placed = false;
        for (const std::size_t group : candidates) {
            if (sameContent(song.samples[groups[group].front()], sample)) {
                groups[group].push_back(index);
                placed = true;
                break;
            }
        }
        if (!placed) {
            candidates.push_back(groups.size());
            groups.push_back({index});
        }
    }
    plan.stats.uniqueSamples = groups.size();

    for (const std::vector<int>& members : groups) {
        const ir::Sample& representative = song.samples[members.front()];
        // Samples are stored at the rate of the first member. The others keep
        // their own rate as a tuning shift.
        const int sourceRate = std::max(
            1,
            static_cast<int>(std::lround(representative.c5Speed))
        );
        double peakRatio = 0.0;
        for (const int index : members) {
            const ir::Sample& sample = song.samples[index];
            peakRatio = std::max(
                peakRatio,
                std::pow(2.0, (usage.maxKey[index] - kMiddleKey) / 12.0) *
                    sample.c5Speed / sourceRate
            );
        }

        // Largest-first budget: a group's BRR bytes at stored rate r are about
        // frames * r / sourceRate * 9 / 16, so the level caps r at the rate
        // whose bytes equal the level.
        int groupMaxRate = options.maxStoredRate;
        if (options.brrByteLevel > 0) {
            const double frames =
                static_cast<double>(representative.pcm.size());
            const double bytesPerRate =
                frames * 9.0 / 16.0 / static_cast<double>(sourceRate);
            const double levelRate =
                static_cast<double>(options.brrByteLevel) / bytesPerRate;
            groupMaxRate = static_cast<int>(std::clamp(
                levelRate,
                static_cast<double>(options.minBudgetRate),
                static_cast<double>(options.maxStoredRate)
            ));
        }
        plan.stats.lowestRateCap =
            std::min(plan.stats.lowestRateCap, groupMaxRate);

        const Conditioned built = conditionGroup(
            representative,
            sourceRate,
            peakRatio,
            groupMaxRate,
            options.minBudgetRate
        );
        const int entry = static_cast<int>(plan.entries.size());
        if (representative.loop == ir::LoopMode::PingPong &&
            hasUsableLoop(representative)) {
            ++plan.stats.pingPongUnrolled;
        }
        if (built.entry.sampleRate < sourceRate) {
            ++plan.stats.downsampled;
        }
        if (built.pitchClamped) {
            ++plan.stats.pitchCeilingEntries;
        }
        if (built.headroomScaled) {
            ++plan.stats.headroomScaledEntries;
        }
        plan.stats.brrBytes +=
            BrrEncoder::encodedBytes(built.entry.pcm.size());
        plan.entries.push_back(built.entry);

        for (const int index : members) {
            const ir::Sample& sample = song.samples[index];
            SampleSlot& slot = plan.slots[index];
            slot.entry = entry;
            slot.cents = 1200.0 * std::log2(sample.c5Speed / sourceRate);
            slot.leadingPadFrames = built.pad;
            slot.frameScale = built.frameScale;
            slot.playedKeyMax = usage.maxKey[index];
        }
    }

    // 9xx offsets: source frames to entry frames, then to the nearest block.
    for (const auto& key : usage.offsets) {
        const auto [sample, offsetByte] = key;
        const SampleSlot& slot = plan.slots[sample];
        if (slot.entry < 0) {
            continue;
        }
        const std::int64_t offsetFrames =
            static_cast<std::int64_t>(offsetByte) * 256;
        const std::size_t sourceFrames = song.samples[sample].pcm.size();
        const EmbeddedSample& entry = plan.entries[slot.entry];
        const auto blocks =
            static_cast<std::int64_t>(entry.pcm.size() / kBlockFrames);
        const double mapped =
            slot.leadingPadFrames +
            static_cast<double>(offsetFrames) * slot.frameScale;
        const auto block = static_cast<std::int64_t>(
            std::llround(mapped / kBlockFrames)
        );
        if (offsetFrames >= static_cast<std::int64_t>(sourceFrames) ||
            block >= blocks) {
            ++plan.stats.offsetsPastEnd;
            continue;
        }
        OffsetAlias alias;
        alias.entry = slot.entry;
        alias.block = static_cast<int>(block);
        alias.path = formatEmbeddedPath(slot.entry, alias.block, slot.cents);
        plan.offsetAliases[key] = alias;
        ++plan.stats.offsetAliases;
    }
    return plan;
}

TrackerSamplePlan buildTrackerSamplePlan(
    const TrackerModule& module,
    const SamplePipelineOptions& options
) {
    return buildTrackerSamplePlan(
        module,
        unrollTracker(module).usage,
        options
    );
}

} // namespace midi2spc::tracker
