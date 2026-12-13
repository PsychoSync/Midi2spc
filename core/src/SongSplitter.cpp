#include "midi2spc/SongSplitter.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <map>
#include <utility>
#include <vector>

namespace midi2spc {
namespace {

double bpmAt(
    const SongIR& song,
    std::int64_t tick
) {
    double bpm = 120.0;
    for (const TempoEvent& event : song.tempo_events) {
        if (event.tick > tick) {
            break;
        }
        if (event.bpm > 0.0) {
            bpm = event.bpm;
        }
    }
    return bpm;
}

double secondsAtTick(
    const SongIR& song,
    std::int64_t tick
) {
    double seconds = 0.0;
    std::int64_t position = 0;
    double bpm = 120.0;
    for (const TempoEvent& event : song.tempo_events) {
        const std::int64_t end =
            std::min(tick, event.tick);
        if (end > position) {
            seconds +=
                static_cast<double>(end - position) *
                60.0 /
                (bpm *
                 std::max(
                     1,
                     song.ticks_per_quarter_note
                 ));
            position = end;
        }
        if (event.tick > tick) {
            break;
        }
        if (event.bpm > 0.0) {
            bpm = event.bpm;
        }
    }
    if (tick > position) {
        seconds +=
            static_cast<double>(tick - position) *
            60.0 /
            (bpm *
             std::max(
                 1,
                 song.ticks_per_quarter_note
             ));
    }
    return seconds;
}

std::int64_t tickAtSeconds(
    const SongIR& song,
    double seconds
) {
    if (seconds <= 0.0) {
        return 0;
    }
    const std::int64_t end =
        std::max<std::int64_t>(
            0,
            song.duration_ticks
        );
    std::int64_t low = 0;
    std::int64_t high = end;
    while (low < high) {
        const std::int64_t middle =
            low + (high - low) / 2;
        if (secondsAtTick(song, middle) < seconds) {
            low = middle + 1;
        } else {
            high = middle;
        }
    }
    return std::min(end, low);
}

int barAtTick(
    const SongIR& song,
    std::int64_t tick
) {
    const int numerator =
        song.time_signatures.empty()
            ? 4
            : std::max(
                  1,
                  song.time_signatures.front().numerator
              );
    const int denominator =
        song.time_signatures.empty()
            ? 4
            : std::max(
                  1,
                  song.time_signatures.front().denominator
              );
    const double barTicks =
        static_cast<double>(
            std::max(1, song.ticks_per_quarter_note)
        ) *
        numerator * 4.0 / denominator;
    return static_cast<int>(
        std::ceil(
            static_cast<double>(
                std::max<std::int64_t>(0, tick)
            ) /
            std::max(1.0, barTicks)
        )
    );
}

std::int64_t tickAtBar(
    const SongIR& song,
    int bar
) {
    const int numerator =
        song.time_signatures.empty()
            ? 4
            : std::max(
                  1,
                  song.time_signatures.front().numerator
              );
    const int denominator =
        song.time_signatures.empty()
            ? 4
            : std::max(
                  1,
                  song.time_signatures.front().denominator
              );
    const double barTicks =
        static_cast<double>(
            std::max(1, song.ticks_per_quarter_note)
        ) *
        numerator * 4.0 / denominator;
    return std::min<std::int64_t>(
        std::max<std::int64_t>(
            0,
            song.duration_ticks
        ),
        static_cast<std::int64_t>(
            std::llround(
                static_cast<double>(
                    std::max(0, bar)
                ) *
                barTicks
            )
        )
    );
}

std::vector<std::int64_t> equalBoundaries(
    const SongIR& song,
    int count
) {
    count = std::max(1, count);
    std::vector<std::int64_t> boundaries{
        0
    };
    for (int index = 1; index < count; ++index) {
        boundaries.push_back(
            std::min(
                song.duration_ticks,
                song.duration_ticks * index / count
            )
        );
    }
    boundaries.push_back(song.duration_ticks);
    return boundaries;
}

void appendExactBoundary(
    std::vector<std::int64_t>& boundaries,
    std::int64_t requested,
    std::int64_t endTick,
    int remainingParts
) {
    const std::int64_t previous =
        boundaries.back();
    const std::int64_t latest =
        endTick -
        std::max<std::int64_t>(
            0,
            remainingParts
        );
    const std::int64_t earliest =
        previous + 1;
    boundaries.push_back(
        std::clamp(
            requested,
            std::min(earliest, latest),
            std::max(earliest, latest)
        )
    );
}

} // namespace

double songSecondsAtTick(
    const SongIR& song,
    std::int64_t tick
) {
    return secondsAtTick(song, tick);
}

std::vector<SongSplitRange> SongSplitter::ranges(
    const SongIR& song,
    const OptimizerConfig& config
) {
    if (song.duration_ticks <= 0) {
        return {};
    }
    std::vector<std::int64_t> boundaries;
    if (config.splitMode == SplitMode::TimeSeconds &&
        !config.splitPartLengthsSeconds.empty()) {
        boundaries.push_back(0);
        double position = 0.0;
        const int partCount =
            std::max(1, config.splitPartCount);
        for (int index = 0;
             index < partCount - 1;
             ++index) {
            const double seconds =
                index <
                        static_cast<int>(
                            config
                                .splitPartLengthsSeconds
                                .size()
                        )
                    ? config
                          .splitPartLengthsSeconds[
                              static_cast<std::size_t>(
                                  index
                              )
                          ]
                    : 0.0;
            position += std::max(0.0, seconds);
            appendExactBoundary(
                boundaries,
                tickAtSeconds(song, position),
                song.duration_ticks,
                partCount - index - 1
            );
        }
        boundaries.push_back(
            song.duration_ticks
        );
    } else if (
        config.splitMode == SplitMode::Bars &&
        !config.splitPartLengthsBars.empty()
    ) {
        boundaries.push_back(0);
        int bar = 0;
        const int partCount =
            std::max(1, config.splitPartCount);
        for (int index = 0;
             index < partCount - 1;
             ++index) {
            const int length =
                index <
                        static_cast<int>(
                            config
                                .splitPartLengthsBars
                                .size()
                        )
                    ? config
                          .splitPartLengthsBars[
                              static_cast<std::size_t>(
                                  index
                              )
                          ]
                    : 0;
            bar += std::max(0, length);
            appendExactBoundary(
                boundaries,
                tickAtBar(song, bar),
                song.duration_ticks,
                partCount - index - 1
            );
        }
        boundaries.push_back(
            song.duration_ticks
        );
    } else {
        boundaries = equalBoundaries(
            song,
            config.splitPartCount
        );
    }
    boundaries.erase(
        std::unique(
            boundaries.begin(),
            boundaries.end()
        ),
        boundaries.end()
    );
    if (boundaries.empty() ||
        boundaries.front() != 0) {
        boundaries.insert(
            boundaries.begin(),
            0
        );
    }
    if (boundaries.back() <
        song.duration_ticks) {
        boundaries.push_back(
            song.duration_ticks
        );
    } else {
        boundaries.back() =
            song.duration_ticks;
    }

    std::vector<SongSplitRange> result;
    for (std::size_t index = 1;
         index < boundaries.size();
         ++index) {
        const std::int64_t start =
            boundaries[index - 1];
        const std::int64_t end =
            boundaries[index];
        if (end <= start) {
            continue;
        }
        result.push_back({
            start,
            end,
            secondsAtTick(song, start),
            secondsAtTick(song, end),
            barAtTick(song, start),
            barAtTick(song, end)
        });
    }
    return result;
}

namespace {

// Tracker songs keep pitch and level in controller events, and a window drops
// the ones before its start. A track with a note sounding across the start
// restates, at tick 0, the latest value of each controller it had there, so
// the note keeps the pitch and level it has in the full song.
void restateTrackerState(
    const SongIR& song,
    const SongSplitRange& range,
    std::vector<ControllerEvent>& out
) {
    for (const Track& track : song.tracks) {
        const bool sounding = std::any_of(
            track.notes.begin(),
            track.notes.end(),
            [&](const Note& note) {
                return note.start_tick < range.startTick &&
                       note.start_tick + note.duration_ticks > range.startTick;
            }
        );
        if (!sounding) {
            continue;
        }
        std::map<std::pair<int, int>, const ControllerEvent*> latest;
        for (const ControllerEvent& source : song.controller_events) {
            if (source.track != track.index || source.tick >= range.startTick) {
                continue;
            }
            const auto key = std::make_pair(source.channel, source.controller);
            const auto found = latest.find(key);
            if (found == latest.end() || source.tick >= found->second->tick) {
                latest[key] = &source;
            }
        }
        for (const auto& entry : latest) {
            ControllerEvent restated = *entry.second;
            restated.tick = 0;
            out.push_back(restated);
        }
    }
}

} // namespace

SongIR SongSplitter::slice(
    const SongIR& song,
    const SongSplitRange& range
) {
    SongIR sliced = song;
    sliced.duration_ticks =
        std::max<std::int64_t>(
            0,
            range.endTick - range.startTick
        );
    sliced.tracks.clear();
    for (const Track& sourceTrack : song.tracks) {
        Track track = sourceTrack;
        track.notes.clear();
        for (const Note& sourceNote :
             sourceTrack.notes) {
            const std::int64_t originalEnd =
                sourceNote.start_tick +
                std::max<std::int64_t>(
                    1,
                    sourceNote.duration_ticks
                );
            const std::int64_t start =
                std::max(
                    sourceNote.start_tick,
                    range.startTick
                );
            const std::int64_t end =
                std::min(
                    originalEnd,
                    range.endTick
                );
            if (end <= start) {
                continue;
            }
            Note note = sourceNote;
            note.start_tick =
                start - range.startTick;
            note.duration_ticks =
                end - start;
            track.notes.push_back(
                std::move(note)
            );
        }
        sliced.tracks.push_back(std::move(track));
    }
    sliced.controller_events.clear();
    if (song.source_format != ir::SourceFormat::Midi) {
        restateTrackerState(song, range, sliced.controller_events);
    }
    for (const ControllerEvent& source :
         song.controller_events) {
        if (source.tick < range.startTick ||
            source.tick > range.endTick) {
            continue;
        }
        ControllerEvent event = source;
        event.tick -= range.startTick;
        sliced.controller_events.push_back(
            std::move(event)
        );
    }
    sliced.sustain_spans.clear();
    for (const SustainSpan& source :
         song.sustain_spans) {
        const std::int64_t start =
            std::max(source.start_tick, range.startTick);
        const std::int64_t end =
            std::min(source.end_tick, range.endTick);
        if (end <= start) {
            continue;
        }
        SustainSpan span = source;
        span.start_tick =
            start - range.startTick;
        span.end_tick =
            end - range.startTick;
        sliced.sustain_spans.push_back(
            std::move(span)
        );
    }
    sliced.tempo_events.clear();
    sliced.tempo_events.push_back({
        0,
        bpmAt(song, range.startTick)
    });
    for (const TempoEvent& event :
         song.tempo_events) {
        if (event.tick <= range.startTick ||
            event.tick > range.endTick) {
            continue;
        }
        TempoEvent shifted = event;
        shifted.tick -= range.startTick;
        sliced.tempo_events.push_back(
            shifted
        );
    }
    sliced.time_signatures.clear();
    if (!song.time_signatures.empty()) {
        sliced.time_signatures.push_back(
            song.time_signatures.front()
        );
        sliced.time_signatures.front().tick = 0;
    }
    // Tracker bar boundaries are absolute ticks. The window keeps the ones
    // inside it, measured from its start.
    sliced.bar_boundaries.clear();
    for (const std::int64_t boundary : song.bar_boundaries) {
        if (boundary >= range.startTick &&
            boundary < range.endTick) {
            sliced.bar_boundaries.push_back(
                boundary - range.startTick
            );
        }
    }
    // A window that stops before the song's end is not the looping tail, so it
    // does not jump back. The final window keeps a loop point it contains.
    sliced.loop_start_tick = -1;
    if (range.endTick >= song.duration_ticks &&
        song.loop_start_tick >= range.startTick &&
        song.loop_start_tick < range.endTick) {
        sliced.loop_start_tick =
            song.loop_start_tick - range.startTick;
    }
    return sliced;
}

} // namespace midi2spc
