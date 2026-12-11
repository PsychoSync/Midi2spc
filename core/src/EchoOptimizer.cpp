#include "midi2spc/EchoOptimizer.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <set>
#include <tuple>
#include <utility>
#include <vector>
#include <limits>

namespace midi2spc {
namespace {

struct NoteReference {
    std::size_t trackIndex = 0;
    std::size_t noteIndex = 0;
    Note note;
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

double ticksToMilliseconds(
    const SongIR& song,
    std::int64_t startTick,
    std::int64_t tickCount
) {
    const int ticksPerQuarter =
        std::max(1, song.ticks_per_quarter_note);
    return static_cast<double>(tickCount) * 60'000.0 /
           (bpmAtTick(song, startTick) *
            static_cast<double>(ticksPerQuarter));
}

std::size_t echoDelayEdl(double milliseconds) {
    if (milliseconds <= 0.0) {
        return 1;
    }
    return static_cast<std::size_t>(
        std::ceil(milliseconds / 15.625)
    );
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

EchoOptimizer::EchoOptimizer(OptimizerConfig config)
    : config_(std::move(config)) {}

EchoOptimizationResult EchoOptimizer::optimize(
    const SongIR& source,
    const AramBudget& budget
) const {
    EchoOptimizationResult result;
    result.song = source;
    result.aramBudget = budget;

    if (source.source_format != ir::SourceFormat::Midi) {
        // The MIDI heuristic below removes same-pitch, quieter notes from other
        // tracks. In a tracker song those are real parts, so only the echo the
        // detector found is applied.
        if (source.echo_hint.active) {
            const TrackerEchoHint& hint = source.echo_hint;
            result.parameters.edl = std::clamp(hint.edl, 1, 15);
            result.parameters.efb = std::clamp(hint.efb, 1, 127);
            result.parameters.evolLeft = std::clamp(hint.evol, 1, 127);
            result.parameters.evolRight = result.parameters.evolLeft;
            result.parameters.fir = {6, 12, 24, 44, 24, 12, 6, 0};
            result.echoAramBytes =
                static_cast<std::size_t>(result.parameters.edl) * 2'048;
            result.aramBudget.echo_buffer = result.echoAramBytes;
        }
        return result;
    }

    const int maximumEdl =
        std::clamp(config_.maxEchoDelay, 0, 15);
    if (!config_.extractHardwareEcho || maximumEdl == 0) {
        return result;
    }

    std::vector<NoteReference> notes;
    for (std::size_t trackIndex = 0;
         trackIndex < source.tracks.size();
         ++trackIndex) {
        const Track& track = source.tracks[trackIndex];
        for (std::size_t noteIndex = 0;
             noteIndex < track.notes.size();
             ++noteIndex) {
            notes.push_back({
                trackIndex,
                noteIndex,
                track.notes[noteIndex]
            });
        }
    }

    std::sort(
        notes.begin(),
        notes.end(),
        [](const NoteReference& left, const NoteReference& right) {
            if (left.note.start_tick != right.note.start_tick) {
                return left.note.start_tick < right.note.start_tick;
            }
            if (left.note.pitch != right.note.pitch) {
                return left.note.pitch < right.note.pitch;
            }
            return left.note.velocity > right.note.velocity;
        }
    );

    std::set<std::pair<std::size_t, std::size_t>> removed;
    std::vector<std::pair<std::int64_t, std::int64_t>> delaySamples;
    std::vector<double> volumeRatios;

    std::map<std::pair<std::int64_t, int>, std::size_t> unisons;
    for (std::size_t current = 0;
         current < notes.size();
         ++current) {
        const NoteReference& candidate = notes[current];
        const std::pair<std::int64_t, int> unisonKey{
            candidate.note.start_tick,
            candidate.note.pitch
        };
        auto [entry, inserted] =
            unisons.emplace(unisonKey, current);
        if (inserted) {
            continue;
        }
        const NoteReference& original =
            notes[entry->second];
        if (candidate.note.velocity >= original.note.velocity ||
            candidate.trackIndex == original.trackIndex) {
            continue;
        }
        if (config_.enableDynamicVoiceAllocation &&
            activeNotesAtTick(
                source,
                candidate.note.start_tick
            ) <= 8) {
            continue;
        }
        removed.emplace(
            candidate.trackIndex,
            candidate.noteIndex
        );
        volumeRatios.push_back(
            static_cast<double>(candidate.note.velocity) /
            static_cast<double>(
                std::max(1, original.note.velocity)
            )
        );
    }

    struct EchoPair {
        std::size_t originalIndex = 0;
        std::size_t echoIndex = 0;
        std::int64_t sourceTick = 0;
        std::int64_t delayTicks = 0;
        double volumeRatio = 0.0;
    };

    std::map<int, std::vector<std::size_t>> notesByPitch;
    for (std::size_t index = 0;
         index < notes.size();
         ++index) {
        notesByPitch[notes[index].note.pitch].push_back(index);
    }

    std::vector<EchoPair> pairs;
    for (const auto& [pitch, indices] : notesByPitch) {
        (void)pitch;
        for (std::size_t position = 1;
             position < indices.size();
             ++position) {
            const std::size_t previous = indices[position - 1];
            const std::size_t current = indices[position];
            const NoteReference& original = notes[previous];
            const NoteReference& echo = notes[current];
            const std::int64_t delay =
                echo.note.start_tick - original.note.start_tick;
            if (delay <= 0 ||
                echo.note.velocity >= original.note.velocity ||
                std::abs(
                    echo.note.duration_ticks -
                    original.note.duration_ticks
                ) > std::max<std::int64_t>(
                    1,
                    original.note.duration_ticks / 4
                )) {
                continue;
            }

            const double delayMs =
                ticksToMilliseconds(
                    source,
                    original.note.start_tick,
                    delay
                );
            if (echoDelayEdl(delayMs) >
                static_cast<std::size_t>(maximumEdl)) {
                continue;
            }

            pairs.push_back({
                previous,
                current,
                original.note.start_tick,
                delay,
                static_cast<double>(echo.note.velocity) /
                    static_cast<double>(
                        std::max(1, original.note.velocity)
                    )
            });
        }
    }

    std::map<std::int64_t, std::size_t> delayCounts;
    for (const EchoPair& pair : pairs) {
        ++delayCounts[pair.delayTicks];
    }

    std::int64_t selectedDelay = 0;
    std::size_t selectedCount = 0;
    for (const auto& [delay, count] : delayCounts) {
        if (count > selectedCount) {
            selectedDelay = delay;
            selectedCount = count;
        }
    }

    if (selectedCount >= 2) {
        for (const EchoPair& pair : pairs) {
            if (pair.delayTicks != selectedDelay) {
                continue;
            }
            const NoteReference& echo = notes[pair.echoIndex];
            if (config_.enableDynamicVoiceAllocation &&
                activeNotesAtTick(
                    source,
                    echo.note.start_tick
                ) <= 8) {
                continue;
            }
            removed.emplace(echo.trackIndex, echo.noteIndex);
            delaySamples.emplace_back(pair.sourceTick, pair.delayTicks);
            volumeRatios.push_back(pair.volumeRatio);
        }
    }

    if (removed.empty()) {
        return result;
    }

    for (std::size_t trackIndex = 0;
         trackIndex < result.song.tracks.size();
         ++trackIndex) {
        Track& track = result.song.tracks[trackIndex];
        std::vector<Note> kept;
        kept.reserve(track.notes.size());
        for (std::size_t noteIndex = 0;
             noteIndex < track.notes.size();
             ++noteIndex) {
            if (!removed.contains({trackIndex, noteIndex})) {
                kept.push_back(track.notes[noteIndex]);
            }
        }
        track.notes = std::move(kept);
    }

    double selectedDelayMs = 0.0;
    for (const auto& [sourceTick, delayTicks] : delaySamples) {
        selectedDelayMs = std::max(
            selectedDelayMs,
            ticksToMilliseconds(source, sourceTick, delayTicks)
        );
    }

    int edl = static_cast<int>(echoDelayEdl(selectedDelayMs));
    edl = std::clamp(edl, 1, maximumEdl);

    double averageRatio = 0.5;
    if (!volumeRatios.empty()) {
        double total = 0.0;
        for (const double ratio : volumeRatios) {
            total += ratio;
        }
        averageRatio = total /
                        static_cast<double>(volumeRatios.size());
    }

    const int evol =
        std::clamp(
            static_cast<int>(std::lround(averageRatio * 127.0)),
            1,
            127
        );
    result.parameters.edl = edl;
    result.parameters.efb =
        std::clamp(
            static_cast<int>(std::lround(evol * 0.75)),
            1,
            127
        );
    result.parameters.evolLeft = evol;
    result.parameters.evolRight = evol;
    result.parameters.fir = {6, 12, 24, 44, 24, 12, 6, 0};
    result.removedNoteCount = removed.size();
    result.echoAramBytes =
        static_cast<std::size_t>(edl) * 2'048;
    result.aramBudget.echo_buffer = result.echoAramBytes;
    return result;
}

} // namespace midi2spc
