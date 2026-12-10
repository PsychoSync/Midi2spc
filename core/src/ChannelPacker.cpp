#include "midi2spc/ChannelPacker.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <utility>
#include <vector>

namespace midi2spc {
namespace {

struct NoteLocation {
    std::size_t trackVectorIndex = 0;
    std::size_t noteIndex = 0;
};

struct VoiceGroup {
    int trackIndex = 0;
    int sourceChannel = 0;
    int srcn = 0;
    std::vector<NoteLocation> locations;
    std::vector<Note> notes;
    bool monophonic = false;
};

double bpmAtTick(const SongIR& song, std::int64_t tick) {
    double bpm = 120.0;
    for (const TempoEvent& tempo : song.tempo_events) {
        if (tempo.tick > tick) {
            break;
        }
        bpm = tempo.bpm;
    }
    return bpm > 0.0 ? bpm : 120.0;
}

std::int64_t releaseGapTicks(
    const SongIR& song,
    std::int64_t tick,
    int gapMilliseconds
) {
    const double bpm = bpmAtTick(song, tick);
    const double ticksPerQuarter =
        static_cast<double>(std::max(
            1,
            song.ticks_per_quarter_note
        ));
    return static_cast<std::int64_t>(std::ceil(
        static_cast<double>(std::max(0, gapMilliseconds)) *
        bpm * ticksPerQuarter / 60'000.0
    ));
}

bool groupsDoNotOverlap(
    const SongIR& song,
    const std::vector<VoiceGroup>& groups,
    const std::vector<std::size_t>& packedGroups,
    const VoiceGroup& candidate,
    int gapMilliseconds
) {
    for (const std::size_t groupIndex : packedGroups) {
        const VoiceGroup& existing = groups[groupIndex];
        for (const Note& first : existing.notes) {
            for (const Note& second : candidate.notes) {
                const Note& earlier =
                    first.start_tick <= second.start_tick
                        ? first
                        : second;
                const Note& later =
                    first.start_tick <= second.start_tick
                        ? second
                        : first;
                const std::int64_t gap =
                    releaseGapTicks(
                        song,
                        earlier.start_tick,
                        gapMilliseconds
                    );
                if (later.start_tick <
                    earlier.start_tick +
                        earlier.duration_ticks +
                        gap) {
                    return false;
                }
            }
        }
    }
    return true;
}

} // namespace

ChannelPacker::ChannelPacker(OptimizerConfig config)
    : config_(std::move(config)) {}

ChannelPackingResult ChannelPacker::pack(const SongIR& source) const {
    ChannelPackingResult result;
    result.song = source;

    std::map<
        std::pair<int, int>,
        std::size_t
    > groupIndices;
    std::vector<VoiceGroup> groups;

    for (std::size_t trackIndex = 0;
         trackIndex < source.tracks.size();
         ++trackIndex) {
        const Track& track = source.tracks[trackIndex];
        for (std::size_t noteIndex = 0;
             noteIndex < track.notes.size();
             ++noteIndex) {
            const Note& note = track.notes[noteIndex];
            const int sourceMidiChannel =
                note.source_midi_channel >= 0
                    ? note.source_midi_channel
                    : note.channel;
            const std::pair<int, int> key{
                track.index,
                sourceMidiChannel
            };
            auto [entry, inserted] =
                groupIndices.emplace(key, groups.size());
            if (inserted) {
                VoiceGroup group;
                group.trackIndex = track.index;
                group.sourceChannel = sourceMidiChannel;
                group.srcn = note.srcn != 0
                    ? note.srcn
                    : std::max(
                        1,
                        (track.index * 16) + note.channel + 1
                    );
                groups.push_back(std::move(group));
            }

            VoiceGroup& group = groups[entry->second];
            group.locations.push_back({trackIndex, noteIndex});
            group.notes.push_back(note);
        }
    }

    result.originalChannelCount = groups.size();
    if (!config_.enableHocketChannelPacking || groups.empty()) {
        result.packedChannelCount = groups.size();
        return result;
    }

    for (VoiceGroup& group : groups) {
        std::sort(
            group.notes.begin(),
            group.notes.end(),
            [](const Note& left, const Note& right) {
                if (left.start_tick != right.start_tick) {
                    return left.start_tick < right.start_tick;
                }
                return left.pitch < right.pitch;
            }
        );
        group.monophonic = true;
        for (std::size_t noteIndex = 1;
             noteIndex < group.notes.size();
             ++noteIndex) {
            const Note& previous = group.notes[noteIndex - 1];
            const Note& current = group.notes[noteIndex];
            if (current.start_tick <
                previous.start_tick + previous.duration_ticks) {
                group.monophonic = false;
                break;
            }
        }
    }

    std::vector<std::vector<std::size_t>> packedGroups;
    std::vector<std::size_t> order(groups.size());
    for (std::size_t index = 0; index < order.size(); ++index) {
        order[index] = index;
    }
    std::sort(
        order.begin(),
        order.end(),
        [&](std::size_t left, std::size_t right) {
            return groups[left].notes.size() >
                   groups[right].notes.size();
        }
    );

    for (const std::size_t groupIndex : order) {
        bool assigned = false;
        if (groups[groupIndex].monophonic) {
            for (std::vector<std::size_t>& packed :
                 packedGroups) {
                bool allMonophonic = true;
                for (const std::size_t existingIndex : packed) {
                    if (!groups[existingIndex].monophonic) {
                        allMonophonic = false;
                        break;
                    }
                }
                if (allMonophonic &&
                    groupsDoNotOverlap(
                        source,
                        groups,
                        packed,
                        groups[groupIndex],
                        config_.minHocketGapMs
                    )) {
                    packed.push_back(groupIndex);
                    assigned = true;
                    break;
                }
            }
        }

        if (!assigned) {
            packedGroups.push_back({groupIndex});
        }
    }

    for (std::size_t packedChannel = 0;
         packedChannel < packedGroups.size();
         ++packedChannel) {
        for (const std::size_t groupIndex :
             packedGroups[packedChannel]) {
            const VoiceGroup& group = groups[groupIndex];
            for (const NoteLocation& location :
                 group.locations) {
                Note& note =
                    result.song
                        .tracks[location.trackVectorIndex]
                        .notes[location.noteIndex];
                note.channel =
                    static_cast<int>(packedChannel);
                note.srcn = group.srcn;
            }
        }
    }

    result.packedChannelCount = packedGroups.size();
    result.channelsFreed =
        static_cast<int>(
            result.originalChannelCount -
            result.packedChannelCount
        );
    return result;
}

} // namespace midi2spc
