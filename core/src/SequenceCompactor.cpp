#include "midi2spc/SequenceCompactor.h"
#include "midi2spc/SpcSequenceEncoder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <string>
#include <tuple>
#include <vector>

namespace midi2spc {
namespace {

CompactSequenceEvent normalize(
    const CompactSequenceEvent& source,
    const SongIR& song,
    int targetPpq
) {
    CompactSequenceEvent event = source;
    const double ratio =
        static_cast<double>(targetPpq) /
        static_cast<double>(
            std::max(1, song.ticks_per_quarter_note)
        );
    event.tick = static_cast<std::int64_t>(
        std::llround(
            static_cast<double>(event.tick) * ratio
        )
    );
    event.durationTicks = static_cast<int>(
        std::max<std::int64_t>(
            1,
            std::llround(
                static_cast<double>(
                    event.durationTicks
                ) * ratio
            )
        )
    );
    return event;
}

double quantizedTickMilliseconds(
    const SongIR& song,
    std::int64_t targetTick,
    int targetPpq
) {
    const std::int64_t sourceTick =
        static_cast<std::int64_t>(
            std::llround(
                static_cast<double>(targetTick) *
                static_cast<double>(
                    std::max(
                        1,
                        song.ticks_per_quarter_note
                    )
                ) /
                static_cast<double>(targetPpq)
            )
        );
    double bpm = 120.0;
    double milliseconds = 0.0;
    std::int64_t currentTick = 0;
    const int sourcePpq =
        std::max(1, song.ticks_per_quarter_note);
    for (const TempoEvent& tempo :
         song.tempo_events) {
        const std::int64_t next =
            std::min(sourceTick, tempo.tick);
        if (next > currentTick) {
            milliseconds +=
                static_cast<double>(
                    next - currentTick
                ) * 60'000.0 /
                (bpm * sourcePpq);
            currentTick = next;
        }
        if (tempo.tick > sourceTick) {
            break;
        }
        bpm =
            tempo.bpm > 0.0 ? tempo.bpm : bpm;
    }
    if (sourceTick > currentTick) {
        milliseconds +=
            static_cast<double>(
                sourceTick - currentTick
            ) * 60'000.0 /
            (bpm * sourcePpq);
    }
    return milliseconds;
}

// Exact bar identity for folding. Two bars share a routine only when every
// event matches and every event starts at the same millisecond offset, so
// tempo changes inside a bar can never be folded into a wrong-speed copy.
// With transposed matching, pitches are compared relative to the first
// pitched event of the bar.
using BarRow = std::array<std::int64_t, 12>;
using BarKey = std::vector<BarRow>;

// Millisecond offsets land exactly on half-milliseconds for many tempos
// (for example 62.5 ms at 120 BPM and 24 PPQ). A consistent upward bias
// makes identical bars round identically despite floating-point error.
constexpr double kTieBias = 1e-6;

int referencePitch(const std::vector<CompactSequenceEvent>& events) {
    for (const CompactSequenceEvent& event : events) {
        if (event.op == CompactSequenceOp::NoteOn ||
            event.op == CompactSequenceOp::NoteOff ||
            event.op == CompactSequenceOp::PitchSlide) {
            return event.pitch;
        }
    }
    return 0;
}

BarKey barKey(
    const std::vector<CompactSequenceEvent>& events,
    double startMilliseconds,
    bool transposed,
    int reference
) {
    BarKey key;
    key.reserve(events.size());
    for (const CompactSequenceEvent& event : events) {
        const bool pitched =
            event.op == CompactSequenceOp::NoteOn ||
            event.op == CompactSequenceOp::NoteOff ||
            event.op == CompactSequenceOp::PitchSlide;
        const int pitch =
            pitched && transposed
                ? event.pitch - reference
                : (pitched ? event.pitch : 0);
        key.push_back({
            static_cast<std::int64_t>(event.op),
            event.channel,
            pitch,
            event.velocity,
            event.durationTicks,
            static_cast<std::int64_t>(event.sampleIndex),
            event.controller,
            event.value,
            event.isPercussion ? 1 : 0,
            event.velocityLeft,
            event.velocityRight,
            std::llround(
                event.milliseconds - startMilliseconds +
                kTieBias
            )
        });
    }
    return key;
}

// Size of a bar or routine body in the real encoding, including the waits
// needed to reach its end.
std::size_t blockBytes(const SequenceBar& bar) {
    return estimateSequenceBlockBytes(
        bar.events,
        bar.startMilliseconds,
        bar.endMilliseconds
    );
}

// Smallest change of each tracker control that a listener can hear, in the
// control's own units. Volume and pan are 0..127. A pitch slide is in 1/256
// semitone, so this deadband is about 4 cents.
constexpr int kTrackerVolumeDeadband = 3;
constexpr int kTrackerPanDeadband = 4;
constexpr int kTrackerPitchDeadband = 10;

// Lossy thinning for tracker songs. A controller or pitch slide is kept when
// it moves by a perceptible amount from the last value the sequence sets for
// its key. The error of the held value is therefore bounded by the deadband.
// The last event of each key is always kept so every control ends where the
// song leaves it. A note-on resets the keys of its channel, because the note
// writes its own volume and pitch.
std::vector<CompactSequenceEvent> thinTrackerControllers(
    const std::vector<CompactSequenceEvent>& events,
    int scale
) {
    const int volumeDeadband = kTrackerVolumeDeadband * scale;
    const int panDeadband = kTrackerPanDeadband * scale;
    const int pitchDeadband = kTrackerPitchDeadband * scale;
    const auto keyOf = [](const CompactSequenceEvent& event) {
        const std::int64_t kind =
            event.op == CompactSequenceOp::PitchSlide ? 1 : 0;
        return (static_cast<std::int64_t>(event.channel) << 40) |
               (kind << 32) |
               static_cast<std::uint32_t>(event.controller);
    };
    const auto isControl = [](const CompactSequenceEvent& event) {
        return event.op == CompactSequenceOp::Controller ||
               event.op == CompactSequenceOp::PitchSlide;
    };

    std::map<std::int64_t, std::size_t> lastIndex;
    for (std::size_t index = 0; index < events.size(); ++index) {
        if (isControl(events[index])) {
            lastIndex[keyOf(events[index])] = index;
        }
    }

    // The first pass updates each key once per tick, where the change is
    // audible, so fades stay smooth. Retry passes hold longer (3 and 6
    // ticks): fewer events, at the cost of steppier fades.
    const std::int64_t interval =
        scale <= 1 ? 1 : (scale == 2 ? 3 : 6);
    struct Held {
        std::int64_t tick = 0;
        int value = 0;
        int volume = 0;
        int pan = 0;
    };
    std::map<std::int64_t, Held> held;
    std::vector<CompactSequenceEvent> kept;
    kept.reserve(events.size());
    for (std::size_t index = 0; index < events.size(); ++index) {
        const CompactSequenceEvent& event = events[index];
        if (event.op == CompactSequenceOp::NoteOn) {
            const auto channel = static_cast<std::int64_t>(event.channel);
            for (auto it = held.begin(); it != held.end();) {
                if ((it->first >> 40) == channel) {
                    it = held.erase(it);
                } else {
                    ++it;
                }
            }
            kept.push_back(event);
            continue;
        }
        if (!isControl(event)) {
            kept.push_back(event);
            continue;
        }

        const std::int64_t key = keyOf(event);
        const bool isLast = lastIndex[key] == index;
        const auto found = held.find(key);
        const bool isFirst = found == held.end();
        Held next;
        next.tick = event.tick;
        bool changed = false;
        if (event.op == CompactSequenceOp::PitchSlide) {
            next.value = event.value;
            changed = !isFirst &&
                std::abs(event.value - found->second.value) >= pitchDeadband;
        } else if (event.controller == kTrackerStereoController) {
            // Packed as volume * 256 + pan.
            next.volume = event.value / 256;
            next.pan = event.value % 256;
            changed = !isFirst &&
                (std::abs(next.volume - found->second.volume) >=
                     volumeDeadband ||
                 std::abs(next.pan - found->second.pan) >= panDeadband);
        } else {
            next.value = event.value;
            changed = !isFirst &&
                std::abs(event.value - found->second.value) >= volumeDeadband;
        }
        // Pitch is never held: a slide moves by more than the deadband on
        // every tick, and a held value would turn the glide into steps.
        const bool due = isFirst || isLast ||
            (changed &&
             (event.op == CompactSequenceOp::PitchSlide ||
              event.tick - found->second.tick >= interval));
        if (due) {
            held[key] = next;
            kept.push_back(event);
        }
    }
    return kept;
}

} // namespace


SequenceCompactor::SequenceCompactor(
    OptimizerConfig config
)
    : config_(std::move(config)) {}

SequenceCompactionResult SequenceCompactor::compact(
    const SongIR& song,
    const std::vector<CompactSequenceEvent>& source
) const {
    SequenceCompactionResult result;
    const int sourcePeak =
        calculatePolyphony(song)
            .max_simultaneous_notes;
    // Quantization and controller thinning change timing or values, so they
    // only run when the caller asks for them (over-budget songs). Subroutine
    // folding is lossless and always uses exact bar identity.
    const bool lossyAllowed =
        !config_.enableDynamicVoiceAllocation ||
        sourcePeak <= 0 ||
        config_.forceLossySequenceCompression;
    const bool preserveTimingFidelity = !lossyAllowed;
    const bool extractSubroutines =
        config_.extractSubroutines;
    result.effectivePpq =
        config_.enableSequenceCompression
            ? (preserveTimingFidelity
                   ? std::max(
                         1,
                         song
                             .ticks_per_quarter_note
                     )
                   : std::clamp(
                         config_.targetPpq,
                         24,
                         96
                     ))
            : std::max(1, song.ticks_per_quarter_note);
    result.rawEvents = source;
    result.rawBytes = estimateSequenceBlockBytes(
        source,
        0.0,
        std::numeric_limits<double>::quiet_NaN()
    );
    if (!config_.enableSequenceCompression) {
        if (!source.empty()) {
            SequenceBar rawBar;
            rawBar.events = source;
            rawBar.endMilliseconds =
                source.back().milliseconds;
            result.mainBars.push_back(
                std::move(rawBar)
            );
        }
        result.compressedBytes =
            result.rawBytes;
        return result;
    }

    std::vector<CompactSequenceEvent> normalized;
    normalized.reserve(source.size());
    for (const CompactSequenceEvent& event : source) {
        CompactSequenceEvent normalizedEvent =
            config_.enableSequenceCompression
                ? normalize(
                    event,
                    song,
                    result.effectivePpq
                )
                : event;
        if (config_.enableSequenceCompression) {
            normalizedEvent.milliseconds =
                quantizedTickMilliseconds(
                    song,
                    normalizedEvent.tick,
                    result.effectivePpq
                );
        }
        normalized.push_back(normalizedEvent);
    }
    std::sort(
        normalized.begin(),
        normalized.end(),
        [](const CompactSequenceEvent& left,
           const CompactSequenceEvent& right) {
            if (left.tick != right.tick) {
                return left.tick < right.tick;
            }
            if (left.channel != right.channel) {
                return left.channel < right.channel;
            }
            return compactSequencePriority(left.op) <
                   compactSequencePriority(right.op);
        }
    );

    if (config_.thinContinuousControllers &&
        !preserveTimingFidelity &&
        song.source_format == ir::SourceFormat::Midi) {
        std::vector<CompactSequenceEvent> thinned;
        std::int64_t previousStep = -1;
        std::int64_t previousControllerKey = -1;
        int previousValue = -1;
        for (const CompactSequenceEvent& event :
             normalized) {
            if (event.op !=
                    CompactSequenceOp::Controller &&
                event.op !=
                    CompactSequenceOp::PitchSlide) {
                thinned.push_back(event);
                continue;
            }
            const std::int64_t step =
                event.tick /
                std::max(
                    1,
                    result.effectivePpq / 4
                );
            const std::int64_t key =
                (static_cast<std::int64_t>(
                    event.channel
                ) << 16) |
                event.controller;
            if (step == previousStep &&
                key == previousControllerKey) {
                continue;
            }
            if (key == previousControllerKey &&
                std::abs(event.value - previousValue) <
                    2) {
                continue;
            }
            thinned.push_back(event);
            previousStep = step;
            previousControllerKey = key;
            previousValue = event.value;
        }
        normalized = std::move(thinned);
    } else if (config_.thinContinuousControllers &&
               !preserveTimingFidelity) {
        normalized = thinTrackerControllers(
            normalized,
            std::max(1, config_.trackerThinningScale)
        );
    }

    const std::int64_t barTicks =
        static_cast<std::int64_t>(
            result.effectivePpq * 4
        );
    // Tracker songs slice bars where the unroller recorded them: at pattern
    // starts and every 16 rows, so repeats of a pattern cut into the same bars
    // whatever the speed. MIDI keeps fixed bars. The boundaries are scaled
    // to the same tick domain normalize() uses.
    const bool patternBars = !song.bar_boundaries.empty();
    std::vector<std::int64_t> bounds;
    if (patternBars) {
        const double ratio =
            static_cast<double>(result.effectivePpq) /
            static_cast<double>(
                std::max(1, song.ticks_per_quarter_note)
            );
        bounds.reserve(song.bar_boundaries.size());
        for (const std::int64_t boundary : song.bar_boundaries) {
            bounds.push_back(static_cast<std::int64_t>(
                std::llround(static_cast<double>(boundary) * ratio)
            ));
        }
    }
    struct BarSpan {
        std::int64_t index = 0;
        std::int64_t start = 0;
        std::int64_t end = 0;
    };
    const auto spanOf = [&](std::int64_t tick) {
        BarSpan span;
        if (!patternBars) {
            span.index = tick / barTicks;
            span.start = span.index * barTicks;
            span.end = span.start + barTicks;
            return span;
        }
        const auto next = std::upper_bound(bounds.begin(), bounds.end(), tick);
        const auto found = next - bounds.begin();
        span.index = std::max<std::int64_t>(found - 1, 0);
        span.start = found > 0 ? bounds[static_cast<std::size_t>(found - 1)] : 0;
        span.end = next != bounds.end()
            ? *next
            : std::max<std::int64_t>(
                  static_cast<std::int64_t>(std::llround(
                      static_cast<double>(song.duration_ticks) *
                      static_cast<double>(result.effectivePpq) /
                      static_cast<double>(
                          std::max(1, song.ticks_per_quarter_note)
                      ))),
                  tick + 1
              );
        return span;
    };
    std::map<std::int64_t, SequenceBar> bars;
    std::map<std::int64_t, std::int64_t> barStartTick;
    for (const CompactSequenceEvent& event :
         normalized) {
        const BarSpan span = spanOf(event.tick);
        SequenceBar& bar = bars[span.index];
        bar.startMilliseconds =
            quantizedTickMilliseconds(
                song,
                span.start,
                result.effectivePpq
            );
        bar.endMilliseconds =
            quantizedTickMilliseconds(
                song,
                span.end,
                result.effectivePpq
            );
        barStartTick[span.index] = span.start;
        bar.events.push_back(event);
    }

    if (!extractSubroutines) {
        result.mainBars.reserve(bars.size());
        for (auto& [barIndex, bar] : bars) {
            for (CompactSequenceEvent& event :
                 bar.events) {
                event.tick -= barStartTick.at(barIndex);
            }
            result.mainBars.push_back(
                std::move(bar)
            );
        }
        for (const SequenceBar& bar : result.mainBars) {
            result.compressedBytes += blockBytes(bar);
        }
        return result;
    }

    // Group bars by exact content (or content up to a pitch transposition).
    // Groups of two or more bars become one subroutine when the encoded
    // routine plus the calls is smaller than the bars written out.
    std::map<BarKey, std::vector<std::int64_t>> groups;
    std::map<std::int64_t, int> references;
    for (auto& [barIndex, bar] : bars) {
        for (CompactSequenceEvent& event :
             bar.events) {
            event.tick -= barStartTick.at(barIndex);
        }
        const int reference =
            referencePitch(bar.events);
        references[barIndex] = reference;
        BarKey key = barKey(
            bar.events,
            bar.startMilliseconds,
            config_.enableTransposedSubroutines,
            reference
        );
        if (patternBars) {
            // Bars of different lengths never share a routine.
            BarRow length{};
            length[0] = -1;
            length[1] = std::llround(
                bar.endMilliseconds - bar.startMilliseconds + kTieBias
            );
            key.push_back(length);
        }
        groups[key].push_back(barIndex);
    }

    std::map<std::int64_t, std::size_t> barRoutine;
    std::size_t nextSubroutine = 0;
    for (const auto& [key, indices] : groups) {
        (void)key;
        if (indices.size() < 2) {
            continue;
        }
        const SequenceBar& first =
            bars.at(indices.front());
        const std::size_t patchPoints = std::count_if(
            first.events.begin(),
            first.events.end(),
            [](const CompactSequenceEvent& event) {
                return event.op ==
                           CompactSequenceOp::NoteOn ||
                       event.op ==
                           CompactSequenceOp::PitchSlide;
            }
        );
        const std::size_t routineBytes =
            blockBytes(first) + 1;
        std::size_t direct = 0;
        std::size_t folded = routineBytes;
        for (const std::int64_t barIndex : indices) {
            const SequenceBar& bar = bars.at(barIndex);
            direct += blockBytes(bar);
            const int transpose =
                references.at(barIndex) -
                references.at(indices.front());
            folded += 3 + 2 +
                      (transpose != 0 &&
                       config_.enableTransposedSubroutines
                           ? patchPoints * 2 * 4
                           : 0);
        }
        if (folded >= direct) {
            continue;
        }

        SequenceSubroutine routine;
        routine.events = first.events;
        routine.startMilliseconds = first.startMilliseconds;
        routine.endMilliseconds = first.endMilliseconds;
        routine.occurrenceCount =
            static_cast<int>(indices.size());
        routine.compressedBytes = routineBytes;
        result.subroutines.push_back(
            std::move(routine)
        );
        for (const std::int64_t barIndex : indices) {
            barRoutine.emplace(barIndex, nextSubroutine);
        }
        ++nextSubroutine;
    }

    std::size_t previousSubroutine =
        result.subroutines.size();
    for (auto& [barIndex, bar] : bars) {
        const auto found = barRoutine.find(barIndex);
        if (found != barRoutine.end()) {
            const std::size_t routine = found->second;
            SequenceBar call;
            call.signature = routine;
            call.startMilliseconds =
                bar.startMilliseconds;
            call.endMilliseconds =
                bar.endMilliseconds;
            call.transpose =
                references.at(barIndex) -
                referencePitch(
                    result.subroutines[routine].events
                );
            if (!config_.enableTransposedSubroutines) {
                call.transpose = 0;
            }
            result.mainBars.push_back(
                std::move(call)
            );
            if (routine == previousSubroutine) {
                ++result.loopCount;
            }
            previousSubroutine = routine;
        } else {
            result.mainBars.push_back(
                std::move(bar)
            );
        }
    }
    result.subroutineCount =
        result.subroutines.size();

    std::size_t compressed = 0;
    for (const SequenceSubroutine& routine :
         result.subroutines) {
        compressed += routine.compressedBytes;
    }
    for (const SequenceBar& bar :
         result.mainBars) {
        if (bar.events.empty() &&
            bar.signature <
                result.subroutines.size()) {
            compressed += 3;
            if (bar.transpose != 0) {
                compressed += 2;
            }
        } else {
            compressed += blockBytes(bar);
        }
    }
    result.compressedBytes =
        std::max<std::size_t>(1, compressed);
    return result;
}
} // namespace midi2spc
