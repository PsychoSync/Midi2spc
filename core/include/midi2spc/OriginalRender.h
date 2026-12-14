#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace midi2spc {

// Plays a tracker module through libxmp, the reference player, and returns
// its audio as interleaved stereo 16-bit frames at `sampleRate`. The song is
// rendered once, up to its first loop point. Throws if the module cannot be
// loaded.
[[nodiscard]] std::vector<std::int16_t> renderTrackerOriginal(
    const std::string& path,
    int sampleRate
);

} // namespace midi2spc
