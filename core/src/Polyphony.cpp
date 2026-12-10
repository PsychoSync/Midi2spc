#include "midi2spc/SongIR.h"

#include <algorithm>
#include <cstdint>
#include <map>
#include <utility>

namespace midi2spc {

PolyphonyStats calculatePolyphony(const SongIR& song) {
    std::map<std::int64_t, int> boundaries;

    for (const Track& track : song.tracks) {
        for (const Note& note : track.notes) {
            if (note.duration_ticks <= 0) {
                continue;
            }
            boundaries[note.start_tick] += 1;
            boundaries[note.start_tick + note.duration_ticks] -= 1;
        }
    }

    if (boundaries.empty() || song.duration_ticks <= 0) {
        return {};
    }

    int active_notes = 0;
    int max_notes = 0;
    std::int64_t previous_tick = 0;
    double weighted_density = 0.0;

    for (const auto& [tick, change] : boundaries) {
        if (tick > previous_tick) {
            const std::int64_t segment = tick - previous_tick;
            weighted_density +=
                static_cast<double>(active_notes) *
                static_cast<double>(segment);
        }

        active_notes += change;
        max_notes = std::max(max_notes, active_notes);

        previous_tick = std::max(previous_tick, tick);
    }

    if (previous_tick < song.duration_ticks) {
        const std::int64_t segment = song.duration_ticks - previous_tick;
        weighted_density +=
            static_cast<double>(active_notes) *
            static_cast<double>(segment);
    }

    return {
        max_notes,
        weighted_density / static_cast<double>(song.duration_ticks)
    };
}

} // namespace midi2spc
