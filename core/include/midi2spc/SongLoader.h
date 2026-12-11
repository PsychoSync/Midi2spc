#pragma once

#include "midi2spc/SongIR.h"

#include <string>

namespace midi2spc {

// True for the tracker module formats (.mod, .s3m, .xm, .it), matched without
// regard to case.
[[nodiscard]] bool isTrackerSongPath(const std::string& path);

// True for every format loadSongAsSongIR reads (.mid, .midi and the tracker
// formats).
[[nodiscard]] bool isSupportedSongPath(const std::string& path);

// Loads a song file as SongIR: a MIDI file through parseMidiFile, a tracker
// module through loadTrackerAsSongIR.
[[nodiscard]] SongIR loadSongAsSongIR(
    const std::string& path,
    const OptimizerConfig& config = {}
);

// Loads a tracker module: loadTrackerModule, the echo detector when
// config.detectEchoChannels is set, unrollTracker, buildTrackerSamplePlan and
// ir::toSongIR. The result has source_format set to the module's format.
[[nodiscard]] SongIR loadTrackerAsSongIR(
    const std::string& path,
    const OptimizerConfig& config = {}
);

} // namespace midi2spc
