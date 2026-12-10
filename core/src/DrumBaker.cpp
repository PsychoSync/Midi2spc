#include "midi2spc/DrumBaker.h"

#include "midi2spc/DrumDetector.h"
#include "midi2spc/SDspModel.h"
#include "midi2spc/SoundFontBank.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <numbers>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

namespace midi2spc {
namespace {

// The prototype estimates tail overlap with a 120 BPM reference tempo.
constexpr double kReferenceSecondsPerQuarter = 0.5;
constexpr double kTailOverlapWeight = 0.35;
constexpr double kUtilityScale = 100.0;
constexpr double kDbPerDecade = 40.0;
constexpr std::size_t kBlockFrames = 16;
constexpr std::size_t kBlockBytes = 9;
constexpr int kDefaultSampleRate = 16'000;
constexpr int kBakedPriority = 100;
constexpr double kResampleHalfWidth = 8.0;

constexpr const char* kNoteNames[] = {
    "C", "C#", "D", "D#", "E", "F",
    "F#", "G", "G#", "A", "A#", "B"
};

struct Piece {
    std::string name;
    double seconds = 0.0;
    // Length at the bake rate, the frame count the BRR cost is based on.
    std::size_t frames = 0;
    std::vector<float> pcm;
};

struct Hit {
    std::size_t trackPos = 0;
    std::size_t notePos = 0;
    std::int64_t startTick = 0;
    std::int64_t durationTicks = 0;
    int pitch = 0;
    int velocity = 0;
};

struct Cluster {
    std::int64_t startTick = 0;
    std::vector<Hit> hits;
};

struct Group {
    std::vector<int> pitches;
    std::vector<int> levels;
    std::vector<std::size_t> clusters;
};

struct Candidate {
    std::size_t group = 0;
    std::size_t hitCount = 0;
    std::size_t brrBytes = 0;
    std::size_t frames = 0;
    std::int64_t utility = 0;
};

std::size_t brrBlocksFor(std::size_t frames) {
    return std::max<std::size_t>(1, (frames + kBlockFrames - 1) / kBlockFrames);
}

// Windowed-sinc resampler. The filter is only active when going down, so
// frequencies above the target Nyquist do not alias into the baked sample.
std::vector<float> resampleTo(
    const std::vector<std::int16_t>& input,
    int fromRate,
    int toRate,
    std::size_t outputFrames
) {
    std::vector<float> output(outputFrames, 0.0f);
    if (input.empty() || fromRate <= 0 || toRate <= 0) {
        return output;
    }
    const double ratio =
        static_cast<double>(fromRate) / static_cast<double>(toRate);
    const double cutoff =
        std::min(1.0, static_cast<double>(toRate) / fromRate);
    const double halfWidth = kResampleHalfWidth / cutoff;
    for (std::size_t frame = 0; frame < outputFrames; ++frame) {
        const double position = static_cast<double>(frame) * ratio;
        const auto first = static_cast<std::ptrdiff_t>(
            std::max(0.0, std::ceil(position - halfWidth))
        );
        const auto last = std::min(
            static_cast<std::ptrdiff_t>(input.size()) - 1,
            static_cast<std::ptrdiff_t>(
                std::floor(position + halfWidth)
            )
        );
        double accumulated = 0.0;
        double weightSum = 0.0;
        for (std::ptrdiff_t index = first; index <= last; ++index) {
            const double distance =
                position - static_cast<double>(index);
            const double argument = cutoff * std::numbers::pi * distance;
            const double sinc = std::abs(argument) < 1e-12
                ? 1.0
                : std::sin(argument) / argument;
            const double window =
                0.5 + 0.5 * std::cos(
                    std::numbers::pi * distance / halfWidth
                );
            const double weight = sinc * window;
            accumulated += weight * input[static_cast<std::size_t>(index)];
            weightSum += weight;
        }
        output[frame] = weightSum != 0.0
            ? static_cast<float>(accumulated / weightSum)
            : 0.0f;
    }
    return output;
}

std::vector<int> quantizedLevels(
    const std::vector<int>& velocities,
    double dbStep
) {
    const double reference = static_cast<double>(
        std::max(1, velocities.front())
    );
    std::vector<int> levels;
    levels.reserve(velocities.size());
    for (const int velocity : velocities) {
        const double db = kDbPerDecade *
            std::log10(static_cast<double>(std::max(1, velocity)) / reference);
        levels.push_back(
            static_cast<int>(std::nearbyint(db / dbStep))
        );
    }
    return levels;
}

} // namespace

std::vector<std::size_t> solveDrumBakeKnapsack(
    const std::vector<DrumKnapsackItem>& items,
    std::size_t budgetBytes
) {
    if (budgetBytes == 0 || items.empty()) {
        return {};
    }
    const std::size_t capacity = budgetBytes / kBlockBytes;
    const std::size_t count = items.size();
    std::vector<std::int64_t> best(capacity + 1, 0);
    std::vector<std::vector<std::uint8_t>> taken(
        count,
        std::vector<std::uint8_t>(capacity + 1, 0)
    );
    std::vector<std::size_t> weights(count, 0);

    for (std::size_t item = 0; item < count; ++item) {
        const std::size_t weight =
            std::max<std::size_t>(1, items[item].brrBytes / kBlockBytes);
        weights[item] = weight;
        const std::int64_t value = items[item].utility;
        // Descending, so best[block - weight] still holds the previous row.
        for (std::size_t block = capacity + 1; block-- > weight;) {
            const std::int64_t withItem = best[block - weight] + value;
            if (withItem > best[block]) {
                best[block] = withItem;
                taken[item][block] = 1;
            }
        }
    }

    std::vector<std::size_t> chosen;
    std::size_t block = capacity;
    for (std::size_t item = count; item-- > 0;) {
        if (taken[item][block]) {
            chosen.push_back(item);
            block -= weights[item];
        }
    }
    std::reverse(chosen.begin(), chosen.end());
    return chosen;
}

std::string drumBakeNoteName(int pitch) {
    return std::string(kNoteNames[pitch % 12]) +
           std::to_string(pitch / 12 - 2);
}

void assignBundledDrumSamplesForBaking(
    OptimizerConfig& config,
    const SongIR& song,
    const SampleBank& bank
) {
    for (const Track& track : song.tracks) {
        for (const Note& note : track.notes) {
            if (!note.is_percussion ||
                config.drumSampleAssignments.contains(note.pitch)) {
                continue;
            }
            const std::optional<std::string> path =
                bank.bestDrumSample(
                    note.pitch,
                    DrumDetector::percussionInfo(note.pitch).name
                );
            if (path.has_value()) {
                config.drumSampleAssignments[note.pitch] = *path;
            }
        }
    }
}

DrumBaker::DrumBaker(OptimizerConfig config, const SampleBank* sampleBank)
    : config_(std::move(config)), sampleBank_(sampleBank) {}

DrumBakeResult DrumBaker::bake(
    const SongIR& source,
    int firstRecipeId
) const {
    DrumBakeResult result;
    result.song = source;
    result.report.budgetBytes = config_.drumBakeBudgetBytes;
    if (!config_.enableDrumBaking) {
        return result;
    }

    std::vector<Hit> hits;
    std::map<int, std::string> pathByPitch;
    for (std::size_t trackPos = 0; trackPos < source.tracks.size();
         ++trackPos) {
        const std::vector<Note>& notes = source.tracks[trackPos].notes;
        for (std::size_t notePos = 0; notePos < notes.size(); ++notePos) {
            const Note& note = notes[notePos];
            if (!note.is_percussion) {
                continue;
            }
            hits.push_back({
                trackPos,
                notePos,
                note.start_tick,
                note.duration_ticks,
                note.pitch,
                note.velocity
            });
            if (!note.bundled_sample_path.empty() &&
                !isSoundFontSamplePath(note.bundled_sample_path)) {
                pathByPitch.emplace(note.pitch, note.bundled_sample_path);
            }
        }
    }
    result.report.percussionNoteCount = hits.size();
    if (hits.empty()) {
        return result;
    }
    std::stable_sort(
        hits.begin(),
        hits.end(),
        [](const Hit& left, const Hit& right) {
            if (left.startTick != right.startTick) {
                return left.startTick < right.startTick;
            }
            return left.pitch < right.pitch;
        }
    );

    const int sampleRate = config_.drumBakeSampleRate > 0
        ? config_.drumBakeSampleRate
        : kDefaultSampleRate;
    const double dbStep = std::max(config_.drumBakeDbStep, 1e-6);
    const int minHits = std::max(1, config_.drumBakeMinHits);
    const std::int64_t window =
        std::max(0, config_.drumBakeWindowTicks);
    const double ticksPerQuarter = static_cast<double>(
        std::max(1, source.ticks_per_quarter_note)
    );

    std::map<int, Piece> pieces;
    if (sampleBank_ != nullptr) {
        for (const auto& [pitch, path] : pathByPitch) {
            const std::optional<BrrSample> brr =
                sampleBank_->addmusicKSample(path);
            if (!brr.has_value() || brr->sampleRate <= 0) {
                continue;
            }
            const std::vector<std::int16_t> native =
                decodeBrrSamples(brr->bytes);
            if (native.empty()) {
                continue;
            }
            Piece piece;
            piece.name = drumBakeNoteName(pitch);
            piece.seconds =
                static_cast<double>(native.size()) / brr->sampleRate;
            piece.frames = static_cast<std::size_t>(
                std::ceil(piece.seconds * sampleRate)
            );
            piece.pcm = resampleTo(
                native,
                brr->sampleRate,
                sampleRate,
                piece.frames
            );
            DrumBakePiece info;
            info.pitch = pitch;
            info.name = piece.name;
            info.samplePath = path;
            info.seconds = piece.seconds;
            info.frames = piece.frames;
            info.soloBrrBytes = brrBlocksFor(piece.frames) * kBlockBytes;
            info.storedBrrBytes = brr->bytes.size();
            result.report.soloKitBytes += info.soloBrrBytes;
            result.report.storedKitBytes += info.storedBrrBytes;
            result.report.pieces.push_back(info);
            pieces.emplace(pitch, std::move(piece));
        }
    }

    // SoundFont drums without a bundled sample play their zone's own PCM, so
    // they bake from the same data. The zone's playback ratio is applied, as
    // the SPC compiler plays it.
    const std::shared_ptr<const SoundFontBank> soundFont =
        config_.useSoundFontForSpc
            ? cachedSoundFont(config_.soundFontPath)
            : nullptr;
    if (soundFont != nullptr) {
        std::set<int> pitches;
        for (const Hit& hit : hits) {
            pitches.insert(hit.pitch);
        }
        for (const int pitch : pitches) {
            if (pieces.contains(pitch)) {
                continue;
            }
            const std::vector<Sf2NoteRegion> layers =
                soundFontNoteLayers(*soundFont, true, 0, 0, pitch, 100);
            if (layers.empty()) {
                continue;
            }
            const Sf2NoteRegion& region = layers.front();
            const std::vector<std::int16_t> native =
                soundFont->spanPcm(region.span);
            const int playedRate = std::max(
                1,
                static_cast<int>(std::lround(
                    region.span.sourceRate * region.playbackRatio
                ))
            );
            if (native.empty()) {
                continue;
            }
            Piece piece;
            piece.name = drumBakeNoteName(pitch);
            piece.seconds =
                static_cast<double>(native.size()) / playedRate;
            piece.frames = static_cast<std::size_t>(
                std::ceil(piece.seconds * sampleRate)
            );
            piece.pcm = resampleTo(
                native,
                playedRate,
                sampleRate,
                piece.frames
            );
            DrumBakePiece info;
            info.pitch = pitch;
            info.name = piece.name;
            info.seconds = piece.seconds;
            info.frames = piece.frames;
            info.soloBrrBytes = brrBlocksFor(piece.frames) * kBlockBytes;
            info.storedBrrBytes =
                brrBlocksFor(native.size()) * kBlockBytes;
            result.report.soloKitBytes += info.soloBrrBytes;
            result.report.storedKitBytes += info.storedBrrBytes;
            result.report.pieces.push_back(info);
            pieces.emplace(pitch, std::move(piece));
        }
    }

    std::vector<Cluster> clusters;
    for (const Hit& hit : hits) {
        if (clusters.empty() ||
            hit.startTick - clusters.back().startTick > window) {
            clusters.push_back({hit.startTick, {}});
        }
        clusters.back().hits.push_back(hit);
    }
    result.report.clusterCount = clusters.size();

    // Per cluster: the loudest hit of each distinct piece, keyed by pitch.
    std::vector<std::map<int, Hit>> distinct(clusters.size());
    for (std::size_t index = 0; index < clusters.size(); ++index) {
        for (const Hit& hit : clusters[index].hits) {
            auto [slot, inserted] = distinct[index].emplace(hit.pitch, hit);
            if (!inserted && hit.velocity > slot->second.velocity) {
                slot->second = hit;
            }
        }
        ++result.report.polyphonyBefore[
            static_cast<int>(distinct[index].size())
        ];
    }

    std::vector<Group> groups;
    std::map<std::pair<std::vector<int>, std::vector<int>>, std::size_t>
        groupIndex;
    std::vector<std::int64_t> clusterGroup(clusters.size(), -1);
    for (std::size_t index = 0; index < clusters.size(); ++index) {
        if (distinct[index].size() < 2) {
            continue;
        }
        std::vector<Hit> ordered;
        bool sampled = true;
        for (const auto& [pitch, hit] : distinct[index]) {
            if (!pieces.contains(pitch)) {
                sampled = false;
                break;
            }
            ordered.push_back(hit);
        }
        if (!sampled) {
            continue;
        }
        std::stable_sort(
            ordered.begin(),
            ordered.end(),
            [&](const Hit& left, const Hit& right) {
                const Piece& a = pieces.at(left.pitch);
                const Piece& b = pieces.at(right.pitch);
                if (a.seconds != b.seconds) {
                    return a.seconds > b.seconds;
                }
                return a.name < b.name;
            }
        );

        std::vector<int> pitches;
        std::vector<int> velocities;
        for (const Hit& hit : ordered) {
            pitches.push_back(hit.pitch);
            velocities.push_back(hit.velocity);
        }
        const std::vector<int> levels =
            quantizedLevels(velocities, dbStep);
        const auto key = std::make_pair(pitches, levels);
        const auto found = groupIndex.find(key);
        std::size_t group = 0;
        if (found == groupIndex.end()) {
            group = groups.size();
            groupIndex.emplace(key, group);
            groups.push_back({pitches, levels, {}});
        } else {
            group = found->second;
        }
        groups[group].clusters.push_back(index);
        clusterGroup[index] = static_cast<std::int64_t>(group);
    }

    std::vector<Candidate> candidates;
    for (std::size_t group = 0; group < groups.size(); ++group) {
        const Group& entry = groups[group];
        const std::size_t count = entry.clusters.size();
        if (count < static_cast<std::size_t>(minHits)) {
            continue;
        }
        std::size_t frames = 0;
        for (const int pitch : entry.pitches) {
            frames = std::max(frames, pieces.at(pitch).frames);
        }

        double overlap = 0.0;
        for (const std::size_t index : entry.clusters) {
            if (index + 1 >= clusters.size()) {
                continue;
            }
            const double seconds =
                static_cast<double>(
                    clusters[index + 1].startTick -
                    clusters[index].startTick
                ) / ticksPerQuarter * kReferenceSecondsPerQuarter;
            int longTails = 0;
            for (const int pitch : entry.pitches) {
                if (pieces.at(pitch).seconds > seconds) {
                    ++longTails;
                }
            }
            if (longTails >= 2) {
                overlap += kTailOverlapWeight * (longTails - 1);
            }
        }

        const std::size_t voicesSaved = entry.pitches.size() - 1;
        Candidate candidate;
        candidate.group = group;
        candidate.hitCount = count;
        candidate.frames = frames;
        candidate.brrBytes = brrBlocksFor(frames) * kBlockBytes;
        candidate.utility = static_cast<std::int64_t>(std::nearbyint(
            (static_cast<double>(count * voicesSaved) + overlap) *
            kUtilityScale
        ));
        candidates.push_back(candidate);
    }
    std::stable_sort(
        candidates.begin(),
        candidates.end(),
        [](const Candidate& left, const Candidate& right) {
            if (left.utility != right.utility) {
                return left.utility > right.utility;
            }
            return left.brrBytes < right.brrBytes;
        }
    );

    std::vector<DrumKnapsackItem> items;
    items.reserve(candidates.size());
    for (const Candidate& candidate : candidates) {
        items.push_back({candidate.brrBytes, candidate.utility});
    }
    const std::vector<std::size_t> chosen =
        solveDrumBakeKnapsack(items, config_.drumBakeBudgetBytes);

    std::vector<std::int64_t> clusterRecipe(clusters.size(), -1);
    std::map<std::size_t, std::vector<std::size_t>> trackRemovals;
    std::vector<std::vector<Note>> triggersByTrack(source.tracks.size());

    for (std::size_t rank = 0; rank < chosen.size(); ++rank) {
        const Candidate& candidate = candidates[chosen[rank]];
        const Group& entry = groups[candidate.group];
        const int recipeId = firstRecipeId + static_cast<int>(rank);
        const std::size_t blocks = brrBlocksFor(candidate.frames);
        const std::size_t paddedFrames = blocks * kBlockFrames;

        std::vector<float> mixed(paddedFrames, 0.0f);
        BakedDrumCombo combo;
        combo.recipeId = recipeId;
        combo.hitCount = candidate.hitCount;
        combo.voicesSaved =
            candidate.hitCount * (entry.pitches.size() - 1);
        combo.brrBytes = blocks * kBlockBytes;
        combo.pcmFrames = paddedFrames;
        combo.pitches = entry.pitches;
        for (std::size_t slot = 0; slot < entry.pitches.size(); ++slot) {
            const Piece& constituent = pieces.at(entry.pitches[slot]);
            const double db =
                static_cast<double>(entry.levels[slot]) * dbStep;
            combo.gainsDb.push_back(db);
            const float gain = static_cast<float>(
                std::pow(10.0, db / kDbPerDecade)
            );
            for (std::size_t frame = 0;
                 frame < constituent.pcm.size();
                 ++frame) {
                mixed[frame] += gain * constituent.pcm[frame];
            }
        }

        PcmSample baked;
        baked.sampleRate = sampleRate;
        baked.basePitch = entry.pitches.front();
        baked.loop = false;
        baked.priority = kBakedPriority;
        baked.samples.reserve(paddedFrames);
        for (const float value : mixed) {
            baked.samples.push_back(static_cast<std::int16_t>(
                std::lround(std::clamp(value, -32768.0f, 32767.0f))
            ));
        }

        MergedSampleRecipe recipe;
        recipe.rootPitch = entry.pitches.front();
        for (const int pitch : entry.pitches) {
            recipe.intervalSemitones.push_back(pitch - recipe.rootPitch);
        }
        recipe.sampleBytes = static_cast<std::uint32_t>(combo.brrBytes);
        recipe.occurrenceCount = static_cast<int>(candidate.hitCount);
        recipe.sourcePercussion = true;
        recipe.bakedPcm = std::make_shared<const PcmSample>(std::move(baked));
        result.recipes.push_back(recipe);

        result.report.bakedBytes += combo.brrBytes;
        result.report.triggersSaved += combo.voicesSaved;
        result.report.combos.push_back(combo);

        for (const std::size_t index : entry.clusters) {
            clusterRecipe[index] = recipeId;
        }
    }

    for (std::size_t index = 0; index < clusters.size(); ++index) {
        const std::int64_t recipeId = clusterRecipe[index];
        if (recipeId < 0) {
            result.report.polyphonyAfter[
                static_cast<int>(distinct[index].size())
            ] += 1;
            continue;
        }
        result.report.polyphonyAfter[1] += 1;

        const Cluster& cluster = clusters[index];
        std::int64_t longest = 0;
        std::size_t destination = std::numeric_limits<std::size_t>::max();
        for (const Hit& hit : cluster.hits) {
            trackRemovals[hit.trackPos].push_back(hit.notePos);
            longest = std::max(longest, hit.durationTicks);
            destination = std::min(destination, hit.trackPos);
        }

        const Group& group = groups[static_cast<std::size_t>(
            clusterGroup[index]
        )];
        const Hit& anchorHit = distinct[index].at(group.pitches.front());
        Note trigger =
            source.tracks[anchorHit.trackPos].notes[anchorHit.notePos];
        trigger.start_tick = cluster.startTick;
        trigger.duration_ticks = longest;
        trigger.baked_sample_id = static_cast<int>(recipeId);
        trigger.bundled_sample_path.clear();
        triggersByTrack[destination].push_back(trigger);
    }

    for (std::size_t trackPos = 0; trackPos < result.song.tracks.size();
         ++trackPos) {
        const auto removed = trackRemovals.find(trackPos);
        if (removed == trackRemovals.end() &&
            triggersByTrack[trackPos].empty()) {
            continue;
        }
        std::vector<Note>& notes = result.song.tracks[trackPos].notes;
        std::vector<bool> drop(notes.size(), false);
        if (removed != trackRemovals.end()) {
            for (const std::size_t notePos : removed->second) {
                drop[notePos] = true;
            }
        }
        std::vector<Note> remaining;
        remaining.reserve(notes.size());
        for (std::size_t notePos = 0; notePos < notes.size(); ++notePos) {
            if (!drop[notePos]) {
                remaining.push_back(notes[notePos]);
            }
        }
        for (const Note& trigger : triggersByTrack[trackPos]) {
            remaining.push_back(trigger);
        }
        std::stable_sort(
            remaining.begin(),
            remaining.end(),
            [](const Note& left, const Note& right) {
                if (left.start_tick != right.start_tick) {
                    return left.start_tick < right.start_tick;
                }
                return left.pitch < right.pitch;
            }
        );
        notes = std::move(remaining);
    }

    return result;
}

} // namespace midi2spc
