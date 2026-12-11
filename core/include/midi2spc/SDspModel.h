#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace midi2spc {

// Sample periods of the S-DSP envelope and noise counter (snes_spc
// counter_rates, 32 kHz). Index is the 5-bit rate, 0 meaning "never".
inline constexpr std::array<int, 32> kSDspCounterPeriods = {
    0, 2048, 1536, 1280, 1024, 768, 640, 512,
    384, 320, 256, 192, 160, 128, 96, 80,
    64, 48, 40, 32, 24, 20, 16, 12,
    10, 8, 6, 5, 4, 3, 2, 1,
};

// S-DSP noise generator: a 15-bit LFSR advanced once every
// counter_rates[noiseClock] samples at 32 kHz (FLG bits 0-4). Returns the
// voice value (noise << 1) for `count` output samples, starting at the
// hardware reset state.
[[nodiscard]] std::vector<std::int16_t> sDspNoiseSamples(
    int noiseClock,
    std::size_t count
);

// Picks the noise clock whose output has the same short-lag autocorrelation
// as a 32 kHz sample. Noise samples do not resolve to a unique clock, so this
// matches the spectrum's coloring, not an exact step rate.
[[nodiscard]] int chooseNoiseClock(const std::vector<std::int16_t>& pcm32k);

// True when a 32 kHz sample has no periodicity at any lag up to 512 samples,
// the signature of a noise generator sample rather than a tone.
[[nodiscard]] bool looksLikeNoise(const std::vector<std::int16_t>& pcm32k);

// Decodes BRR blocks with the exact S-DSP rules (snes_spc decode_brr).
[[nodiscard]] std::vector<std::int16_t> decodeBrrSamples(
    const std::vector<std::uint8_t>& bytes
);

// One voice as the S-DSP plays it, for simulating the mix before export.
struct MixVoice {
    bool noise = false;
    // Decoded BRR of the voice's sample; owned by the caller.
    const std::vector<std::int16_t>* pcm = nullptr;
    // First frame played. Nonzero for a sample started partway in (9xx).
    std::size_t startFrame = 0;
    bool loop = false;
    std::size_t loopStart = 0;      // frames in pcm
    std::size_t loopEnd = 0;        // exclusive
    double step = 1.0;              // stored frames per output sample
    int adsr1 = 0x8F;
    int adsr2 = 0xE0;
    int volumeLeft = 0;             // 0..127
    int volumeRight = 0;
    std::int64_t onSample = 0;      // key-on, in 32 kHz output samples
    std::int64_t offSample = -1;    // key-off, or -1 to hold to the end
    std::uint8_t releaseGain = 0;   // GAIN code for the release, 0 for key-off
};

// Simulates the S-DSP mix of the voices sample by sample at 32 kHz and returns
// the highest output amplitude, where 1.0 is full scale. Includes envelopes,
// interpolated pitch stepping, loops, the noise generator, and per-channel
// volumes. Echo and pitch modulation are not modeled.
[[nodiscard]] double simulateMixPeak(
    const std::vector<MixVoice>& voices,
    int noiseClock,
    std::int64_t outputSamples
);

} // namespace midi2spc
