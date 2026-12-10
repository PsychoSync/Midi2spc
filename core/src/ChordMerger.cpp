#include "midi2spc/ChordMerger.h"

#include <algorithm>
#include <cstdlib>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

namespace midi2spc {
namespace {

struct ClusterNote {
    int trackIndex = 0;
    std::size_t noteIndex = 0;
    Note note;
};

struct ChordCluster {
    std::int64_t startTick = 0;
    std::vector<int> pitches;
    std::vector<int> intervalSignature;
    std::vector<ClusterNote> notes;
};

std::string joinSignature(const std::vector<int>& signature) {
    std::ostringstream stream;
    for (std::size_t i = 0; i < signature.size(); ++i) {
        if (i != 0) {
            stream << ',';
        }
        stream << signature[i];
    }
    return stream.str();
}

// Chords are only interchangeable when they were played by the same
// instrument; otherwise a recipe baked from one preset would be reused for
// another. The instrument is taken from the cluster's lowest note, which is
// also the note the merged trigger inherits.
const ClusterNote* instrumentNote(
    const ChordCluster& cluster,
    int lowestPitch
) {
    for (const ClusterNote& clusterNote : cluster.notes) {
        if (clusterNote.note.pitch == lowestPitch) {
            return &clusterNote;
        }
    }
    return nullptr;
}

std::string clusterKey(
    const ChordCluster& cluster,
    int lowestPitch,
    bool allowPitchShiftedReuse
) {
    std::string instrument = "unknown";
    if (const ClusterNote* root =
            instrumentNote(cluster, lowestPitch)) {
        instrument =
            std::to_string(root->note.gm_program) + ":" +
            std::to_string(root->note.gm_bank) + ":" +
            (root->note.is_percussion ? "drum" : "melodic");
    }
    if (allowPitchShiftedReuse) {
        return "transposed:" + instrument + ":" +
               joinSignature(cluster.intervalSignature);
    }
    return "exact:" + std::to_string(lowestPitch) + ":" +
           instrument + ":" +
           joinSignature(cluster.intervalSignature);
}

int activeNotesAtTick(
    const SongIR& song,
    std::int64_t tick
) {
    int count = 0;
    for (const Track& track : song.tracks) {
        for (const Note& note : track.notes) {
            if (note.start_tick <= tick &&
                note.start_tick +
                    note.duration_ticks >
                    tick) {
                ++count;
            }
        }
    }
    return count;
}

} // namespace

ChordMerger::ChordMerger(OptimizerConfig config)
    : config_(std::move(config)) {}

ChordMergeResult ChordMerger::merge(const SongIR& source) const {
    ChordMergeResult result;
    result.song = source;
    result.aramBudget = {};

    if (!config_.enableSampleMerging) {
        return result;
    }

    const int tolerance =
        std::max(0, config_.chordTickTolerance);

    std::vector<ClusterNote> orderedNotes;
    for (const Track& track : source.tracks) {
        for (std::size_t noteIndex = 0;
             noteIndex < track.notes.size();
             ++noteIndex) {
            if (track.notes[noteIndex].is_percussion) {
                continue;
            }
            if (!track.notes[noteIndex]
                     .bundled_sample_path
                     .empty()) {
                continue;
            }
            orderedNotes.push_back({
                track.index,
                noteIndex,
                track.notes[noteIndex]
            });
        }
    }

    std::sort(
        orderedNotes.begin(),
        orderedNotes.end(),
        [](const ClusterNote& left, const ClusterNote& right) {
            if (left.note.start_tick != right.note.start_tick) {
                return left.note.start_tick < right.note.start_tick;
            }
            if (left.note.pitch != right.note.pitch) {
                return left.note.pitch < right.note.pitch;
            }
            return left.trackIndex < right.trackIndex;
        }
    );

    std::vector<ChordCluster> clusters;
    for (const ClusterNote& occurrence : orderedNotes) {
        if (clusters.empty() ||
            occurrence.note.start_tick -
                    clusters.back().startTick >
                tolerance) {
            ChordCluster cluster;
            cluster.startTick = occurrence.note.start_tick;
            cluster.notes.push_back(occurrence);
            cluster.pitches.push_back(occurrence.note.pitch);
            clusters.push_back(std::move(cluster));
        } else {
            clusters.back().notes.push_back(occurrence);
            clusters.back().pitches.push_back(
                occurrence.note.pitch
            );
        }
    }

    std::map<std::string, int> occurrenceCounts;
    std::map<std::string, ChordCluster> representativeClusters;
    std::map<std::string, int> representativeRoots;

    for (ChordCluster& cluster : clusters) {
        if (cluster.notes.size() < 2) {
            continue;
        }

        std::sort(
            cluster.pitches.begin(),
            cluster.pitches.end()
        );
        cluster.pitches.erase(
            std::unique(
                cluster.pitches.begin(),
                cluster.pitches.end()
            ),
            cluster.pitches.end()
        );
        if (cluster.pitches.size() < 2) {
            continue;
        }

        const int lowestPitch = cluster.pitches.front();
        cluster.intervalSignature.reserve(cluster.pitches.size());
        for (const int pitch : cluster.pitches) {
            cluster.intervalSignature.push_back(pitch - lowestPitch);
        }

        const std::string key =
            clusterKey(
                cluster,
                lowestPitch,
                config_.allowPitchShiftedChordReuse
            );
        ++occurrenceCounts[key];
        if (!representativeClusters.contains(key)) {
            representativeClusters.emplace(key, cluster);
            representativeRoots.emplace(key, lowestPitch);
        }
    }

    std::set<std::string> eligibleKeys;
    for (const auto& [key, count] : occurrenceCounts) {
        if (count >= std::max(1, config_.minChordOccurrences)) {
            eligibleKeys.insert(key);
        }
    }
    if (config_.enableDynamicVoiceAllocation) {
        std::set<std::string> requiredKeys;
        for (const ChordCluster& cluster : clusters) {
            if (cluster.notes.size() < 2 ||
                cluster.pitches.size() < 2 ||
                activeNotesAtTick(
                    source,
                    cluster.startTick
                ) <= 8) {
                continue;
            }
            const int lowestPitch =
                cluster.pitches.front();
            requiredKeys.insert(
                clusterKey(
                    cluster,
                    lowestPitch,
                    config_
                        .allowPitchShiftedChordReuse
                )
            );
        }
        std::erase_if(
            eligibleKeys,
            [&](const std::string& key) {
                return !requiredKeys.contains(
                    key
                );
            }
        );
    }

    if (eligibleKeys.empty()) {
        return result;
    }

    std::map<std::string, int> recipeIds;
    for (const std::string& key : eligibleKeys) {
        recipeIds.emplace(
            key,
            static_cast<int>(recipeIds.size())
        );
    }

    std::map<int, std::set<std::size_t>> removedByTrack;
    std::map<int, std::vector<Note>> triggersByTrack;

    for (ChordCluster& cluster : clusters) {
        if (cluster.notes.size() < 2 ||
            cluster.pitches.size() < 2) {
            continue;
        }

        const int lowestPitch = cluster.pitches.front();
        const std::string key =
            clusterKey(
                cluster,
                lowestPitch,
                config_.allowPitchShiftedChordReuse
            );
        if (!eligibleKeys.contains(key)) {
            continue;
        }
        if (config_.enableDynamicVoiceAllocation &&
            activeNotesAtTick(
                source,
                cluster.startTick
            ) <= 8) {
            continue;
        }

        int destinationTrack = INT_MAX;
        std::int64_t longestDuration = 0;
        int velocity = 0;
        int channel = 0;
        int program = -1;
        bool percussion = false;
        for (const ClusterNote& clusterNote : cluster.notes) {
            removedByTrack[clusterNote.trackIndex].insert(
                clusterNote.noteIndex
            );
            destinationTrack =
                std::min(destinationTrack, clusterNote.trackIndex);
            longestDuration =
                std::max(
                    longestDuration,
                    clusterNote.note.duration_ticks
                );
            velocity =
                std::max(velocity, clusterNote.note.velocity);
            if (clusterNote.note.pitch == lowestPitch) {
                channel = clusterNote.note.channel;
                program = clusterNote.note.gm_program;
                percussion = clusterNote.note.is_percussion;
            }
        }

        if (destinationTrack == INT_MAX) {
            continue;
        }

        Note trigger;
        trigger.start_tick = cluster.startTick;
        trigger.duration_ticks = longestDuration;
        trigger.pitch = lowestPitch;
        trigger.velocity = velocity;
        trigger.channel = channel;
        trigger.baked_sample_id = recipeIds.at(key);
        trigger.gm_program = program;
        trigger.is_percussion = percussion;
        trigger.bundled_sample_path =
            cluster.notes.empty()
                ? std::string{}
                : cluster.notes.front().note.bundled_sample_path;
        trigger.source_midi_channel = channel;
        trigger.gm_bank =
            cluster.notes.front()
                .note.gm_bank;
        triggersByTrack[destinationTrack].push_back(trigger);
    }

    for (Track& track : result.song.tracks) {
        const auto removed = removedByTrack.find(track.index);
        if (removed == removedByTrack.end()) {
            continue;
        }

        std::vector<Note> remaining;
        remaining.reserve(track.notes.size());
        for (std::size_t i = 0; i < track.notes.size(); ++i) {
            if (!removed->second.contains(i)) {
                remaining.push_back(track.notes[i]);
            }
        }
        std::sort(
            remaining.begin(),
            remaining.end(),
            [](const Note& left, const Note& right) {
                if (left.start_tick != right.start_tick) {
                    return left.start_tick < right.start_tick;
                }
                return left.pitch < right.pitch;
            }
        );
        for (const Note& trigger : triggersByTrack[track.index]) {
            remaining.push_back(trigger);
        }
        std::sort(
            remaining.begin(),
            remaining.end(),
            [](const Note& left, const Note& right) {
                if (left.start_tick != right.start_tick) {
                    return left.start_tick < right.start_tick;
                }
                return left.pitch < right.pitch;
            }
        );
        track.notes = std::move(remaining);
    }

    for (const std::string& key : eligibleKeys) {
        const ChordCluster& representative =
            representativeClusters.at(key);
        MergedSampleRecipe recipe;
        recipe.rootPitch = representativeRoots.at(key);
        recipe.intervalSemitones =
            representative.intervalSignature;
        if (const ClusterNote* root =
                instrumentNote(
                    representative,
                    recipe.rootPitch
                )) {
            recipe.sourceProgram =
                root->note.gm_program;
            recipe.sourceBank = root->note.gm_bank;
            recipe.sourcePercussion =
                root->note.is_percussion;
        }
        recipe.sampleBytes =
            config_.defaultMergedSampleBytes;
        recipe.occurrenceCount =
            occurrenceCounts.at(key);
        result.recipes.push_back(recipe);
    }

    std::uint64_t totalSampleBytes = 0;
    for (const MergedSampleRecipe& recipe : result.recipes) {
        totalSampleBytes += recipe.sampleBytes;
    }
    result.aramBudget = {};
    result.aramBudget.brr_sample_pool =
        totalSampleBytes <= SIZE_MAX
            ? static_cast<std::size_t>(totalSampleBytes)
            : 0;

    return result;
}

} // namespace midi2spc
