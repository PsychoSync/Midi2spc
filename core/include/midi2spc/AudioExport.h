#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace midi2spc::audio {

// True when the build includes the LAME MP3 encoder.
[[nodiscard]] bool mp3EncoderAvailable();

// Writes interleaved stereo 16-bit frames as a RIFF WAV file.
void writeWav(
    const std::string& path,
    const std::vector<std::int16_t>& stereo,
    int sampleRate
);

// Writes interleaved stereo 16-bit frames as an MP3 file at a constant
// bit rate in kilobits per second. Throws when the build has no encoder.
void writeMp3(
    const std::string& path,
    const std::vector<std::int16_t>& stereo,
    int sampleRate,
    int kilobitsPerSecond
);

} // namespace midi2spc::audio
