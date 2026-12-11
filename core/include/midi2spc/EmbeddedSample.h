#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace midi2spc {

// One conditioned tracker sample, ready for the BRR encoder. The data is mono
// 16-bit PCM with a forward loop, or a one-shot. A loop starts on a 16-frame
// block and spans a whole number of blocks.
struct EmbeddedSample {
    std::vector<std::int16_t> pcm;
    // Stored rate, which the S-DSP plays at 32 kHz x pitch.
    int sampleRate = 32'000;
    // Key that plays the stored rate unshifted.
    int rootKey = 60;
    // Tuning compensation for the stored data, in cents. It covers resampling
    // that changes the loop length, so the sample keeps its original pitch.
    double fineCents = 0.0;
    bool loop = false;
    std::uint32_t loopStart = 0;   // frames
    std::uint32_t loopEnd = 0;     // frames, exclusive; pcm.size() when looped
    bool oneShot = true;
};

// Sample paths for embedded samples:
//   embedded:<index>                  the sample from its start
//   embedded:<index>@<block>          from BRR block <block> (9xx offsets)
//   embedded:<index>[@<block>]:<cents>  with a tuning shift in cents
// The shift is part of the path, so slots that differ only in tuning get
// separate directory entries that share the same BRR bytes.
struct EmbeddedPath {
    int sample = -1;
    int block = -1;     // -1: no block offset
    double cents = 0.0;
};

[[nodiscard]] std::string formatEmbeddedPath(
    int sample,
    int block,
    double cents
);

[[nodiscard]] std::optional<EmbeddedPath> parseEmbeddedPath(
    const std::string& path
);

} // namespace midi2spc
