#include "midi2spc/VoiceAllocator.h"

#include <algorithm>
#include <array>
#include <cmath>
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

// A one-shot sample's first milliseconds are its transient (a drum hit's
// attack). Stealing it there drops the hit, so it is protected while any other
// voice can be stolen instead.
constexpr double kOneShotAttackMilliseconds = 60.0;
// A tracker note that reuses an S-DSP channel must not start until the previous
// voice's key-off has finished its release. KON restarts the envelope, so
// starting earlier cuts the old sound in one step. When the reuse falls on the
// tick that voice ended, the voice is ended a tick early instead of delaying
// the newcomer.
constexpr double kTrackerReuseGapMilliseconds = 8.0;
// A channel is still ringing out for as long as its last note's release
// lasts, up to this cap. Tracker notes take a quieter free channel first when
// one exists.
constexpr double kTrackerTailCapMilliseconds = 1'000.0;
// A fade of release_gain per tick falls from full to 1/256 in 256 / gain ticks.
constexpr double kReleaseLevelSteps = 256.0;

// Milliseconds from the song's start to `tick`, using the tempo events.
double trackerMilliseconds(const SongIR& song, std::int64_t tick) {
    const double ticksPerQuarter =
        std::max(1, song.ticks_per_quarter_note);
    double milliseconds = 0.0;
    std::int64_t previous = 0;
    double bpm =
        song.tempo_events.empty() ? 120.0 : song.tempo_events.front().bpm;
    for (const TempoEvent& tempo : song.tempo_events) {
        if (tempo.tick >= tick) {
            break;
        }
        if (tempo.tick > previous) {
            milliseconds += static_cast<double>(tempo.tick - previous) *
                            60'000.0 / (bpm * ticksPerQuarter);
            previous = tempo.tick;
        }
        if (tempo.bpm > 0.0) {
            bpm = tempo.bpm;
        }
    }
    if (tick > previous) {
        milliseconds += static_cast<double>(tick - previous) *
                        60'000.0 / (bpm * ticksPerQuarter);
    }
    return milliseconds;
}

// Milliseconds a released note keeps sounding after `released`: its NNA fade
// or envelope decay, capped at kTrackerTailCapMilliseconds.
double trackerTailMilliseconds(
    const SongIR& song,
    const Note& note,
    std::int64_t released
) {
    double ticks = note.release_ticks;
    if (note.release_gain > 0) {
        ticks = kReleaseLevelSteps / note.release_gain;
    }
    if (ticks <= 0.0) {
        return 0.0;
    }
    const auto endTick = released + static_cast<std::int64_t>(std::ceil(ticks));
    const double length = trackerMilliseconds(song, endTick) -
                          trackerMilliseconds(song, released);
    return std::min(length, kTrackerTailCapMilliseconds);
}

// Victim for a tracker song. An NNA tail goes first, oldest first. Otherwise
// the lowest-priority voice that is not a one-shot inside its attack. Returns
// active.size() when no voice qualifies, so the MIDI rules decide instead.
std::size_t trackerStealVictim(
    const std::vector<AllocatorNote>& active,
    const SongIR& song,
    std::int64_t tick,
    VoicePriorityMode mode
) {
    std::size_t tail = active.size();
    for (std::size_t index = 0; index < active.size(); ++index) {
        if (active[index].note.is_nna_tail &&
            (tail == active.size() ||
             active[index].note.start_tick <
                 active[tail].note.start_tick)) {
            tail = index;
        }
    }
    if (tail != active.size()) {
        return tail;
    }

    const double nowMilliseconds = trackerMilliseconds(song, tick);
    std::size_t victim = active.size();
    for (std::size_t index = 0; index < active.size(); ++index) {
        const AllocatorNote& voice = active[index];
        const bool inAttack =
            voice.note.is_one_shot &&
            nowMilliseconds -
                    trackerMilliseconds(song, voice.note.start_tick) <
                kOneShotAttackMilliseconds;
        if (inAttack) {
            continue;
        }
        if (victim == active.size() ||
            hasLowerPriority(voice, active[victim], mode)) {
            victim = index;
        }
    }
    return victim;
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
    // Tracker songs steal by their own rules (see trackerStealVictim).
    const bool trackerSong =
        source.source_format != ir::SourceFormat::Midi;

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
    // Tracker songs: the tick each S-DSP channel last went free (-1 when it
    // never sounded). A reused channel waits for its release gap, and the free
    // channel released longest ago is chosen first, so a fresh tail keeps
    // ringing whenever another channel is idle.
    std::array<std::int64_t, 8> releasedAt{};
    releasedAt.fill(-1);
    // Tracker songs: whether a voice's last release carries a tail (a fade or
    // envelope decay). A plain key-off is silent within milliseconds.
    std::array<bool, 8> releasedWithTail{};
    // Tracker songs: index in result.allocations of the voice that last sounded
    // on each channel, so a reuse at its release tick can end it a tick early.
    std::array<std::size_t, 8> channelAllocation{};
    channelAllocation.fill(std::numeric_limits<std::size_t>::max());
    // Tracker songs: how long that tail sounds after release, in milliseconds.
    std::array<double, 8> releasedTailMilliseconds{};
    // Tracker songs: each pattern channel has a home voice, ranked by its note
    // count (busiest first, voice 0 upward). A repeated pattern then plays on
    // the same voices every time, so its bars match and fold into a subroutine.
    std::map<int, int> homeVoice;
    // Tracker songs: the voice each pattern channel last started a note on.
    std::map<int, int> lastVoice;
    if (trackerSong) {
        std::map<int, int> noteCounts;
        for (const AllocatorNote& candidate : candidates) {
            if (candidate.note.pattern_channel >= 0) {
                ++noteCounts[candidate.note.pattern_channel];
            }
        }
        std::vector<std::pair<int, int>> ranked(noteCounts.begin(), noteCounts.end());
        std::stable_sort(
            ranked.begin(),
            ranked.end(),
            [](const std::pair<int, int>& left, const std::pair<int, int>& right) {
                return left.second > right.second;
            }
        );
        for (std::size_t rank = 0; rank < ranked.size() && rank < 8; ++rank) {
            homeVoice[ranked[rank].first] = static_cast<int>(rank);
        }
    }
    // Tracker songs: a voice that was just released can take a new note only
    // after the reuse gap. Its start moves to the first tick that is at least
    // kTrackerReuseGapMilliseconds past the release, unless the note is too
    // short to wait that long.
    const auto earliestReuse = [&](
        int channel,
        std::int64_t tick,
        std::int64_t end
    ) -> std::int64_t {
        const std::size_t index = static_cast<std::size_t>(channel);
        const std::int64_t released = releasedAt[index];
        if (!trackerSong || released < 0 || released > tick) {
            return tick;
        }
        const double releasedMilliseconds =
            trackerMilliseconds(source, released);
        const double nowMilliseconds = trackerMilliseconds(source, tick);
        if (nowMilliseconds - releasedMilliseconds >=
            kTrackerReuseGapMilliseconds) {
            return tick;
        }
        // The previous note is a plain key-off, so ending it a tick early
        // leaves the full gap while the newcomer starts on its exact tick.
        // Delaying the newcomer by a tick instead smears fast retriggers.
        if (!releasedWithTail[index] &&
            channelAllocation[index] < result.allocations.size()) {
            std::int64_t cut = tick;
            do {
                --cut;
            } while (cut > 0 &&
                     nowMilliseconds - trackerMilliseconds(source, cut) <
                         kTrackerReuseGapMilliseconds);
            AllocatedVoice& previous =
                result.allocations[channelAllocation[index]];
            if (cut > previous.startTick) {
                previous.durationTicks = std::min(
                    previous.durationTicks,
                    cut - previous.startTick
                );
                releasedAt[index] = cut;
                ++result.truncatedNoteCount;
                return tick;
            }
        }
        std::int64_t start = released;
        while (start < end &&
               trackerMilliseconds(source, start) -
                       releasedMilliseconds <
                   kTrackerReuseGapMilliseconds) {
            ++start;
        }
        // A note too short to wait out the gap keeps its own start.
        return start > tick && start < end ? start : tick;
    };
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
        int trackIndex,
        int patternChannel,
        std::int64_t now
    ) -> int {
        if (trackerSong) {
            // A channel released within the last quarter second is still
            // ringing out, so a free channel that has been quiet longer is
            // preferred. A pattern channel's home voice comes first, then the
            // voice it last used, so repeats keep to the same voices.
            const double nowMilliseconds = trackerMilliseconds(source, now);
            const auto quiet = [&](int index) {
                const std::int64_t released =
                    releasedAt[static_cast<std::size_t>(index)];
                if (released < 0) {
                    return true;
                }
                if (!releasedWithTail[static_cast<std::size_t>(index)]) {
                    return released < now;
                }
                return nowMilliseconds -
                           trackerMilliseconds(source, released) >=
                       releasedTailMilliseconds[static_cast<std::size_t>(index)];
            };
            const auto free = [&](int index) {
                return !channelUsed[static_cast<std::size_t>(index)];
            };
            const auto home = homeVoice.find(patternChannel);
            if (home != homeVoice.end()) {
                // A pattern channel tries its home voice, then the voice it last
                // used, then the other voices in order from home. Repeats make
                // the same choices, so they fold. The last pass skips voices
                // released at this tick, which would need the reuse gap.
                const int first = home->second;
                const auto last = lastVoice.find(patternChannel);
                if (free(first) && quiet(first)) {
                    return first;
                }
                if (last != lastVoice.end() &&
                    free(last->second) && quiet(last->second)) {
                    return last->second;
                }
                for (int step = 0; step < 8; ++step) {
                    const int index = (first + step) % 8;
                    if (free(index) && quiet(index)) {
                        return index;
                    }
                }
                for (int step = 0; step < 8; ++step) {
                    const int index = (first + step) % 8;
                    if (free(index) &&
                        releasedAt[static_cast<std::size_t>(index)] < now) {
                        return index;
                    }
                }
            }
            for (const int index : trackVoiceChannels[trackIndex]) {
                if (free(index) && quiet(index)) {
                    return index;
                }
            }
            int chosen = -1;
            for (int index = 0; index < 8; ++index) {
                if (free(index) && quiet(index) &&
                    (chosen < 0 ||
                     releasedAt[static_cast<std::size_t>(index)] <
                         releasedAt[static_cast<std::size_t>(chosen)])) {
                    chosen = index;
                }
            }
            if (chosen >= 0) {
                return chosen;
            }
            for (int index = 0; index < 8; ++index) {
                if (free(index) &&
                    (chosen < 0 ||
                     releasedAt[static_cast<std::size_t>(index)] <
                         releasedAt[static_cast<std::size_t>(chosen)])) {
                    chosen = index;
                }
            }
            return chosen;
        }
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
                        releasedAt[std::clamp(voice.note.channel, 0, 7)] =
                            voice.effectiveEnd;
                        releasedWithTail[std::clamp(voice.note.channel, 0, 7)] =
                            voice.note.release_gain > 0 ||
                            voice.note.release_ticks > 0.0;
                        releasedTailMilliseconds[std::clamp(voice.note.channel, 0, 7)] =
                            trackerSong
                                ? trackerTailMilliseconds(
                                      source,
                                      voice.note,
                                      voice.effectiveEnd
                                  )
                                : 0.0;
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
                    incoming.trackIndex,
                    incoming.note.pattern_channel,
                    tick
                );
            if (channel >= 0) {
                incoming.note.start_tick =
                    earliestReuse(channel, tick, incoming.effectiveEnd);
                if (trackerSong && incoming.note.pattern_channel >= 0) {
                    lastVoice[incoming.note.pattern_channel] = channel;
                }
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
                allocation.releaseGain =
                    incoming.note.release_gain;
                allocation.releaseTicks = incoming.note.release_ticks;
                allocation.isNnaTail = incoming.note.is_nna_tail;
                allocation.isOneShot = incoming.note.is_one_shot;
                allocation.echoSend = incoming.note.echo_send;
                allocation.pan = incoming.note.pan;
                channelAllocation[static_cast<std::size_t>(channel)] =
                    result.allocations.size();
                result.allocations.push_back(allocation);
            }
            continue;
        }

        if (!config_.enableSmartVoiceStealing) {
            ++result.droppedNoteCount;
            continue;
        }

        std::size_t victimIndex = active.size();
        if (trackerSong) {
            victimIndex = trackerStealVictim(
                active,
                source,
                tick,
                config_.voicePriorityMode
            );
        }
        const bool trackerVictim = victimIndex != active.size();

        for (std::size_t index = 0;
             !trackerVictim && index < active.size();
             ++index) {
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
        releasedAt[std::clamp(channel, 0, 7)] = tick;
        releasedWithTail[std::clamp(channel, 0, 7)] = false;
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
        incoming.note.start_tick =
            earliestReuse(channel, tick, incoming.effectiveEnd);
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
        allocation.releaseGain = incoming.note.release_gain;
        allocation.releaseTicks = incoming.note.release_ticks;
        allocation.isNnaTail = incoming.note.is_nna_tail;
        allocation.isOneShot = incoming.note.is_one_shot;
        allocation.echoSend = incoming.note.echo_send;
        channelAllocation[static_cast<std::size_t>(channel)] =
            result.allocations.size();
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
        track.notes.back().release_gain =
            static_cast<std::uint8_t>(allocation.releaseGain);
        track.notes.back().release_ticks = allocation.releaseTicks;
        track.notes.back().is_nna_tail = allocation.isNnaTail;
        track.notes.back().is_one_shot = allocation.isOneShot;
        track.notes.back().echo_send = allocation.echoSend;
        track.notes.back().pan = allocation.pan;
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
