#pragma once

#include "midi2spc/BrrCodec.h"
#include "midi2spc/SmartTrimLevel.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace midi2spc {

// Loop points in source frames. `end` is exclusive.
struct SourceLoop {
    bool loop = false;
    std::size_t start = 0;
    std::size_t end = 0;
};

// S-DSP ADSR register pair ($xx5/$xx6) for one sample.
struct SDspEnvelope {
    int adsr1 = 0x8F;
    int adsr2 = 0xE0;
};

// Maps a SoundFont volume envelope onto the S-DSP ADSR. Attack is matched in
// time, decay in exponential time constant (tsf's SF2-style decay), and the
// sustain gain in level. Release is not mapped: S-DSP key-off always releases
// at its fixed fast rate.
[[nodiscard]] SDspEnvelope sf2VolumeEnvelopeToSDsp(
    double attackSeconds,
    double decaySeconds,
    double sustainGain
);

// GAIN register value for an exponential release that falls by tsf's curve
// over releaseSeconds. Returns 0 when the release is too short to matter,
// in which case the voice uses the S-DSP's own key-off release.
[[nodiscard]] std::uint8_t sf2ReleaseToGainCode(double releaseSeconds);

// Equal-power channel gains of tsf's pan law; pan is in [-0.5, 0.5].
void sf2PanToChannelGains(double pan, double& left, double& right);

// Lowest stored rate that keeps every frequency audible after playback. A
// note played `maxPlaybackRatio` times faster than the source moves source
// content up to 16 kHz / ratio into the 32 kHz output band, so only that
// band has to be stored. Never above the source rate or `maxRate`, and never
// below `minRate` (or the source rate, when that is lower).
[[nodiscard]] int requiredSampleRate(
    int sourceRate,
    double maxPlaybackRatio,
    int maxRate = 32'000,
    int minRate = 4'000
);

// Windowed-sinc low-pass resampler. Its cutoff is 0.45 of the target rate, so
// the stored band lines up with requiredSampleRate.
[[nodiscard]] std::vector<std::int16_t> resampleLowpass(
    const std::vector<std::int16_t>& input,
    int sourceRate,
    int targetRate
);

// Trims a one-shot source to its useful part: leading silence is removed, and
// the sample ends where its 10 ms RMS envelope last rises above the level's
// threshold below the peak, with a fade-out ending at that point. The rate is
// unchanged.
[[nodiscard]] std::vector<std::int16_t> smartTrimOneShot(
    const std::vector<std::int16_t>& pcm,
    int sourceRate,
    SmartTrimLevel level
);

// Builds the BRR-ready sample for one source sample: resamples to
// `targetRate`, keeps the loop on 16-sample block boundaries with a crossfaded
// seam, and trims and fades one-shot tails. Output length is a multiple of 16.
[[nodiscard]] PcmSample conditionNativeSample(
    const std::vector<std::int16_t>& pcm,
    int sourceRate,
    const SourceLoop& loop,
    int targetRate,
    int rootKey
);

} // namespace midi2spc
