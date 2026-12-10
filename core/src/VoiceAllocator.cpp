#include "midi2spc/VoiceAllocator.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <limits>
#include <map>
#include <vector>

namespace midi2spc {
namespace {

struct AllocatorNote {
    int trackIndex = 0;
    int priorityWeight = 0;
    std::size_t originalNoteIndex = 0;
    int layerIndex = 0;
    Note note;
    std::int64_t originalEnd = 0;
    std::int64_t effectiveEnd = 0;
};

int peakForTrack(const Track& track) {
    std::map<std::int64_t, int> events;
    for (const Note& note : track.notes) {
        if (note.duration_ticks <= 0) {
            continue;
        }
        ++events[note.start_tick];
        --events[
            note.start_tick +
            note.duration_ticks
        ];
    }
    int active = 0;
    int peak = 0;
    for (const auto& [tick, change] : events) {
        (void)tick;
        active += change;
        peak = std::max(peak, active);
    }
    return peak;
}

// A sustain tail is a note whose key has been released but whose sound is
// held by the pedal. A note whose key is still down is never a tail.
bool isSustainTail(const AllocatorNote& voice, std::int64_t tick) {
    return voice.effectiveEnd > voice.originalEnd &&
           voice.originalEnd <= tick &&
           voice.effectiveEnd > tick;
}

bool isInnerChordTone(
    const AllocatorNote& candidate,
    const std::vector<AllocatorNote>& context
) {
    if (context.size() < 3) {
        return false;
    }

    int lowest = std::numeric_limits<int>::max();
    int highest = std::numeric_limits<int>::min();
    for (const AllocatorNote& voice : context) {
        lowest = std::min(lowest, voice.note.pitch);
        highest = std::max(highest, voice.note.pitch);
    }
    if (candidate.note.pitch == lowest ||
        candidate.note.pitch == highest) {
        return false;
    }

    const int interval = (candidate.note.pitch - lowest) % 12;
    return interval == 3 || interval == 4 ||
           interval == 7 || interval == 8 ||
           interval == 9;
}

bool hasLowerPriority(
    const AllocatorNote& left,
    const AllocatorNote& right,
    VoicePriorityMode mode
) {
    if (mode == VoicePriorityMode::MelodyHighest) {
        return left.note.pitch < right.note.pitch;
    }
    if (mode == VoicePriorityMode::BassLowest) {
        return left.note.pitch > right.note.pitch;
    }
    if (left.priorityWeight != right.priorityWeight) {
        return left.priorityWeight < right.priorityWeight;
    }
    return left.note.pitch > right.note.pitch;
}

} // namespace

VoiceAllocator::VoiceAllocator(
    OptimizerConfig config,
    std::shared_ptr<const SoundFontBank> soundFont
)
    : config_(std::move(config)),
      soundFont_(std::move(soundFont)) {}

VoiceAllocationResult VoiceAllocator::allocate(
    const SongIR& source
) const {
    VoiceAllocationResult result;
    result.song = source;
    result.originalPeakPolyphony =
        calculatePolyphony(source).max_simultaneous_notes;
    result.original_peak_polyphony =
        result.originalPeakPolyphony;

    for (Track& track : result.song.tracks) {
        track.notes.clear();
    }

    const int threshold =
        config_.useAllAvailableVoices
            ? 8
            : std::clamp(
                  config_
                      .sustainTailTruncationThreshold,
                  1,
                  8
              );
    const bool preserveSustainTails =
        config_.useAllAvailableVoices ||
        !config_.enableDynamicVoiceAllocation;

    // A note takes one voice per SoundFont layer, as SpcCompiler will play
    // it. Bundled, baked and placeholder samples are always one voice.
    const bool soundFontVoices =
        soundFont_ != nullptr &&
        config_.playAllSoundFontLayers &&
        !config_.useUniversalPlaceholderBrr;
    const auto layerCount = [&](const Note& note) -> int {
        if (!soundFontVoices ||
            !note.bundled_sample_path.empty() ||
            note.baked_sample_id >= 0) {
            return 1;
        }
        const std::size_t layers =
            soundFontNoteLayers(
                *soundFont_,
                note.is_percussion,
                note.gm_bank,
                note.gm_program,
                note.pitch,
                note.velocity
            ).size();
        return static_cast<int>(std::max<std::size_t>(1, layers));
    };

    std::vector<AllocatorNote> candidates;
    for (const Track& track : source.tracks) {
        for (std::size_t noteIndex = 0;
             noteIndex < track.notes.size();
             ++noteIndex) {
            const Note& note = track.notes[noteIndex];
            if (note.duration_ticks <= 0) {
                continue;
            }
            const int layers = layerCount(note);
            for (int layer = 0; layer < layers; ++layer) {
                AllocatorNote candidate;
                candidate.trackIndex = track.index;
                candidate.priorityWeight = track.priority_weight;
                candidate.originalNoteIndex = noteIndex;
                candidate.layerIndex = layer;
                candidate.note = note;
                candidate.originalEnd =
                    note.start_tick + note.duration_ticks;
                candidate.effectiveEnd = candidate.originalEnd;

                if (preserveSustainTails) {
                    for (const SustainSpan& sustain :
                         source.sustain_spans) {
                        const int sourceMidiChannel =
                            note.source_midi_channel >= 0
                                ? note.source_midi_channel
                                : note.channel;
                        if (sustain.track != track.index ||
                            sustain.channel !=
                                sourceMidiChannel) {
                            continue;
                        }
                        if (note.start_tick <=
                                sustain.end_tick &&
                            candidate.originalEnd >=
                                sustain.start_tick) {
                            candidate.effectiveEnd =
                                std::max(
                                    candidate.effectiveEnd,
                                    sustain.end_tick
                                );
                        }
                    }
                }

                candidates.push_back(std::move(candidate));
                ++result.inputNoteCount;
            }
        }
    }

    for (const SustainSpan& sustain :
         source.sustain_spans) {
        if (!preserveSustainTails) {
            break;
        }
        int overlappingVoices = 0;
        for (const AllocatorNote& candidate : candidates) {
            const int sourceMidiChannel =
                candidate.note.source_midi_channel >=
                        0
                    ? candidate.note
                          .source_midi_channel
                    : candidate.note.channel;
            if (candidate.trackIndex != sustain.track ||
                sourceMidiChannel != sustain.channel) {
                continue;
            }
            if (candidate.note.start_tick <= sustain.end_tick &&
                candidate.originalEnd >= sustain.start_tick) {
                ++overlappingVoices;
            }
        }

        if (overlappingVoices <= threshold) {
            continue;
        }

        for (AllocatorNote& candidate : candidates) {
            const int sourceMidiChannel =
                candidate.note
                            .source_midi_channel >=
                        0
                    ? candidate.note
                          .source_midi_channel
                    : candidate.note.channel;
            if (candidate.trackIndex != sustain.track ||
                sourceMidiChannel != sustain.channel) {
                continue;
            }
            if (candidate.note.start_tick > sustain.end_tick ||
                candidate.originalEnd < sustain.start_tick) {
                continue;
            }

            const std::int64_t tail =
                sustain.end_tick - candidate.originalEnd;
            if (tail > 0) {
                candidate.effectiveEnd =
                    candidate.originalEnd + tail / 2;
            }
        }
    }

    std::sort(
        candidates.begin(),
        candidates.end(),
        [&](const AllocatorNote& left, const AllocatorNote& right) {
            if (left.note.start_tick != right.note.start_tick) {
                return left.note.start_tick < right.note.start_tick;
            }
            if (config_.voicePriorityMode ==
                VoicePriorityMode::MelodyHighest) {
                if (left.note.pitch != right.note.pitch) {
                    return left.note.pitch > right.note.pitch;
                }
            } else if (config_.voicePriorityMode ==
                       VoicePriorityMode::BassLowest) {
                if (left.note.pitch != right.note.pitch) {
                    return left.note.pitch < right.note.pitch;
                }
            } else if (left.priorityWeight != right.priorityWeight) {
                return left.priorityWeight > right.priorityWeight;
            }
            if (left.trackIndex != right.trackIndex) {
                return left.trackIndex < right.trackIndex;
            }
            if (left.originalNoteIndex !=
                right.originalNoteIndex) {
                return left.originalNoteIndex <
                       right.originalNoteIndex;
            }
            return left.layerIndex < right.layerIndex;
        }
    );

    std::vector<AllocatorNote> active;
    active.reserve(8);
    std::array<bool, 8> channelUsed{};
    int nextPreferredChannel = 0;
    std::map<int, std::vector<int>> trackVoiceChannels;
    std::map<int, std::vector<int>> reservedTrackChannels;
    if (config_.enableDynamicVoiceAllocation &&
        !config_.useAllAvailableVoices &&
        result.originalPeakPolyphony <= 8) {
        int nextChannel = 0;
        for (const Track& track : source.tracks) {
            const int required =
                peakForTrack(track);
            for (int index = 0;
                 index < required &&
                 nextChannel < 8;
                 ++index) {
                reservedTrackChannels[
                    track.index
                ].push_back(nextChannel++);
            }
        }
    }
    auto chooseFreeChannel = [&](
        int trackIndex
    ) -> int {
        for (const int index :
             reservedTrackChannels[trackIndex]) {
            if (!channelUsed[
                    static_cast<std::size_t>(
                        index
                    )
                ]) {
                return index;
            }
        }
        if (!config_.useAllAvailableVoices) {
            for (const int index :
                 trackVoiceChannels[trackIndex]) {
                if (!channelUsed[
                        static_cast<std::size_t>(
                            index
                        )
                    ]) {
                    return index;
                }
            }
        }
        for (int offset = 0; offset < 8; ++offset) {
            const int index =
                config_.useAllAvailableVoices
                    ? (nextPreferredChannel +
                       offset) %
                      8
                    : offset;
            if (!channelUsed[
                    static_cast<std::size_t>(
                        index
                    )
                ]) {
                return index;
            }
        }
        return -1;
    };

    for (AllocatorNote& incoming : candidates) {
        const std::int64_t tick = incoming.note.start_tick;

        active.erase(
            std::remove_if(
                active.begin(),
                active.end(),
                [&](AllocatorNote& voice) {
                    if (voice.effectiveEnd <= tick) {
                        channelUsed[
                            std::clamp(voice.note.channel, 0, 7)
                        ] = false;
                        return true;
                    }
                    return false;
                }
            ),
            active.end()
        );

        if (static_cast<int>(active.size()) < 8) {
            const int channel =
                chooseFreeChannel(
                    incoming.trackIndex
                );
            if (channel >= 0) {
                std::vector<int>& preferred =
                    trackVoiceChannels[
                        incoming.trackIndex
                    ];
                if (std::find(
                        preferred.begin(),
                        preferred.end(),
                        channel
                    ) == preferred.end()) {
                    preferred.push_back(channel);
                }
                incoming.note.channel = channel;
                channelUsed[channel] = true;
                nextPreferredChannel =
                    (channel + 1) % 8;
                active.push_back(incoming);

                AllocatedVoice allocation;
                allocation.channel = channel;
                allocation.trackIndex = incoming.trackIndex;
                allocation.originalNoteIndex =
                    incoming.originalNoteIndex;
                allocation.layerIndex = incoming.layerIndex;
                allocation.startTick = incoming.note.start_tick;
                allocation.durationTicks =
                    std::max<std::int64_t>(
                        0,
                        incoming.effectiveEnd -
                            incoming.note.start_tick
                    );
                allocation.pitch = incoming.note.pitch;
                allocation.velocity = incoming.note.velocity;
                allocation.srcn = incoming.note.srcn;
                allocation.bakedSampleId =
                    incoming.note.baked_sample_id;
                allocation.adsr1 = incoming.note.adsr1;
                allocation.adsr2 = incoming.note.adsr2;
                allocation.gain = incoming.note.gain;
                allocation.pitchSlideSemitones =
                    incoming.note.pitch_slide_semitones;
                allocation.priorityWeight =
                    incoming.priorityWeight;
                allocation.gmProgram =
                    incoming.note.gm_program;
                allocation.isPercussion =
                    incoming.note.is_percussion;
                allocation.bundledSamplePath =
                    incoming.note.bundled_sample_path;
                allocation.sourceMidiChannel =
                    incoming.note.source_midi_channel >=
                            0
                        ? incoming.note
                              .source_midi_channel
                        : incoming.note.channel;
                allocation.gmBank =
                    incoming.note.gm_bank;
                result.allocations.push_back(allocation);
            }
            continue;
        }

        if (!config_.enableSmartVoiceStealing) {
            ++result.droppedNoteCount;
            continue;
        }

        std::size_t victimIndex = active.size();

        for (std::size_t index = 0; index < active.size(); ++index) {
            if (isSustainTail(active[index], tick)) {
                if (victimIndex == active.size() ||
                    active[index].effectiveEnd >
                        active[victimIndex].effectiveEnd) {
                    victimIndex = index;
                }
            }
        }

        if (victimIndex == active.size() &&
            config_.dropInnerChordTonesFirst) {
            std::vector<AllocatorNote> context = active;
            context.push_back(incoming);
            for (std::size_t index = 0; index < active.size(); ++index) {
                if (isInnerChordTone(active[index], context)) {
                    victimIndex = index;
                    break;
                }
            }
        }

        if (victimIndex == active.size()) {
            victimIndex = 0;
            for (std::size_t index = 1;
                 index < active.size();
                 ++index) {
                if (hasLowerPriority(
                        active[index],
                        active[victimIndex],
                        config_.voicePriorityMode
                    )) {
                    victimIndex = index;
                }
            }
        }

        const int channel = active[victimIndex].note.channel;
        const AllocatorNote victim = active[victimIndex];
        active.erase(active.begin() +
                     static_cast<std::ptrdiff_t>(victimIndex));
        result.stealEvents.push_back({
            tick,
            channel,
            victim.trackIndex,
            victim.note.pitch,
            incoming.trackIndex,
            incoming.note.pitch
        });
        if (victim.originalEnd > tick) {
            ++result.soundingNoteCutCount;
        }
        const auto previousAllocation = std::find_if(
            result.allocations.begin(),
            result.allocations.end(),
            [&](const AllocatedVoice& allocation) {
                return allocation.trackIndex == victim.trackIndex &&
                       allocation.originalNoteIndex ==
                           victim.originalNoteIndex &&
                       allocation.layerIndex == victim.layerIndex;
            }
        );
        if (previousAllocation != result.allocations.end()) {
            const std::int64_t truncatedDuration =
                std::max<std::int64_t>(
                    0,
                    tick -
                        previousAllocation->startTick
                );
            if (truncatedDuration <
                previousAllocation->durationTicks) {
                previousAllocation->durationTicks =
                    truncatedDuration;
                ++result.truncatedNoteCount;
            }
        }
        incoming.note.channel = channel;
        active.push_back(incoming);
        ++result.totalVoiceSteals;

        AllocatedVoice allocation;
        allocation.channel = channel;
        allocation.trackIndex = incoming.trackIndex;
        allocation.originalNoteIndex = incoming.originalNoteIndex;
        allocation.layerIndex = incoming.layerIndex;
        allocation.startTick = incoming.note.start_tick;
        allocation.durationTicks =
            std::max<std::int64_t>(
                0,
                incoming.effectiveEnd - incoming.note.start_tick
            );
        allocation.pitch = incoming.note.pitch;
        allocation.velocity = incoming.note.velocity;
        allocation.srcn = incoming.note.srcn;
        allocation.bakedSampleId =
            incoming.note.baked_sample_id;
        allocation.adsr1 = incoming.note.adsr1;
        allocation.adsr2 = incoming.note.adsr2;
        allocation.gain = incoming.note.gain;
        allocation.pitchSlideSemitones =
            incoming.note.pitch_slide_semitones;
        allocation.priorityWeight =
            incoming.priorityWeight;
        allocation.gmProgram =
            incoming.note.gm_program;
        allocation.isPercussion =
            incoming.note.is_percussion;
        allocation.bundledSamplePath =
            incoming.note.bundled_sample_path;
        allocation.sourceMidiChannel =
            incoming.note.source_midi_channel >= 0
                ? incoming.note.source_midi_channel
                : incoming.note.channel;
        allocation.gmBank =
            incoming.note.gm_bank;
        result.allocations.push_back(allocation);
    }

    for (AllocatedVoice& allocation : result.allocations) {
        Track& track =
            *std::find_if(
                result.song.tracks.begin(),
                result.song.tracks.end(),
                [&](const Track& candidateTrack) {
                    return candidateTrack.index == allocation.trackIndex;
                }
            );
        track.notes.push_back({
            allocation.startTick,
            allocation.durationTicks,
            allocation.pitch,
            allocation.velocity,
            allocation.channel,
            allocation.srcn
        });
        track.notes.back().baked_sample_id =
            allocation.bakedSampleId;
        track.notes.back().adsr1 = allocation.adsr1;
        track.notes.back().adsr2 = allocation.adsr2;
        track.notes.back().gain = allocation.gain;
        track.notes.back().pitch_slide_semitones =
            allocation.pitchSlideSemitones;
        track.notes.back().bundled_sample_path =
            allocation.bundledSamplePath;
        track.notes.back().source_midi_channel =
            allocation.sourceMidiChannel;
        track.notes.back().gm_bank =
            allocation.gmBank;
    }

    for (Track& track : result.song.tracks) {
        std::sort(
            track.notes.begin(),
            track.notes.end(),
            [](const Note& left, const Note& right) {
                if (left.start_tick != right.start_tick) {
                    return left.start_tick < right.start_tick;
                }
                return left.pitch < right.pitch;
            }
        );
    }

    result.compactedPeakPolyphony =
        calculatePolyphony(result.song).max_simultaneous_notes;
    result.compacted_peak_polyphony =
        result.compactedPeakPolyphony;
    result.total_voice_steals =
        result.totalVoiceSteals;
    result.allocatedNoteCount =
        result.allocations.size();
    result.preservedAllNoteOns =
        result.allocatedNoteCount ==
        result.inputNoteCount;
    result.droppedNoteCount =
        result.inputNoteCount -
        std::min(
            result.inputNoteCount,
            result.allocatedNoteCount
        );
    return result;
}

} // namespace midi2spc
