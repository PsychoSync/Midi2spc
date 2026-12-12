#include "midi2spc/SampleConditioning.h"

#include "midi2spc/SDspModel.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <limits>
#include <numbers>
#include <numeric>
#include <optional>
#include <utility>

namespace midi2spc {
namespace {

constexpr double kOutputBandHz = 16'000.0;
constexpr std::size_t kBlock = 16;
constexpr std::size_t kOneShotFade = 32;
constexpr int kSilenceThreshold = 24;

// Sample periods of the S-DSP envelope and noise counter (snes_spc
// counter_rates, 32 kHz). Index is the 5-bit rate, 0 meaning "never".
constexpr std::array<int, 32> kCounterPeriods = kSDspCounterPeriods;
constexpr double kSDspSampleRate = 32'000.0;
// tsf decays by exp(-9.226 t / time), so its time constant is time / 9.226.
// The S-DSP decays by 1/256 per counter period, so its time constant is 256
// periods.
constexpr double kTsfNeperRange = 9.226;

std::size_t ceilToBlock(std::size_t value) {
    return (value + kBlock - 1) / kBlock * kBlock;
}

// Sine and cosine of an angle that advances by a fixed step on each call.
struct Rotor {
    double sine = 0.0;
    double cosine = 1.0;
    double stepSine = 0.0;
    double stepCosine = 1.0;

    // The same step as this rotor, starting from `angle`.
    [[nodiscard]] Rotor startingAt(double angle) const {
        Rotor rotor = *this;
        rotor.sine = std::sin(angle);
        rotor.cosine = std::cos(angle);
        return rotor;
    }

    void advance() {
        const double nextSine = sine * stepCosine + cosine * stepSine;
        cosine = cosine * stepCosine - sine * stepSine;
        sine = nextSine;
    }
};

// A rotor whose step is `angle` per call, with no starting angle yet.
Rotor stepRotor(double angle) {
    Rotor rotor;
    rotor.stepSine = std::sin(angle);
    rotor.stepCosine = std::cos(angle);
    return rotor;
}

std::int16_t roundToSample(double value) {
    return static_cast<std::int16_t>(
        std::clamp(
            std::lround(value),
            -32'768L,
            32'767L
        )
    );
}

} // namespace

SDspEnvelope sf2VolumeEnvelopeToSDsp(
    double attackSeconds,
    double decaySeconds,
    double sustainGain
) {
    const auto& counterPeriods = kCounterPeriods;
    const double kSampleRate = kSDspSampleRate;

    const auto nearestRate = [&](double targetPeriod, int first, int last) {
        int best = first;
        double bestError = std::numeric_limits<double>::max();
        for (int rate = first; rate <= last; ++rate) {
            const double error = std::abs(
                std::log(static_cast<double>(
                    counterPeriods[static_cast<std::size_t>(rate)]
                )) -
                std::log(std::max(targetPeriod, 1.0))
            );
            if (error < bestError) {
                bestError = error;
                best = rate;
            }
        }
        return best;
    };

    SDspEnvelope envelope;

    // Attack: linear, 64 steps of +32 at the attack rate. AR 15 is instant.
    int attackRate = 15;
    if (attackSeconds > 0.002) {
        double bestError = std::numeric_limits<double>::max();
        for (int rate = 0; rate <= 14; ++rate) {
            const double time =
                64.0 *
                counterPeriods[static_cast<std::size_t>(rate * 2 + 1)] /
                kSampleRate;
            const double error = std::abs(
                std::log(time) - std::log(attackSeconds)
            );
            if (error < bestError) {
                bestError = error;
                attackRate = rate;
            }
        }
    }

    // Decay: exponential, 1/256 per period. Its time constant (256 periods)
    // is set equal to tsf's, which is decay / 9.226.
    const double decayPeriod =
        decaySeconds > 0.0
            ? decaySeconds * kSampleRate / (256.0 * kTsfNeperRange)
            : 1.0;
    int decayRate = 0;
    double bestDecayError = std::numeric_limits<double>::max();
    for (int candidate = 0; candidate <= 7; ++candidate) {
        const double error = std::abs(
            std::log(static_cast<double>(
                counterPeriods[static_cast<std::size_t>(
                    candidate * 2 + 16
                )]
            )) -
            std::log(std::max(decayPeriod, 1.0))
        );
        if (error < bestDecayError) {
            bestDecayError = error;
            decayRate = candidate;
        }
    }

    // Sustain level: (SL + 1) / 8 of full scale; SL 7 reaches full level.
    const double gain = std::clamp(sustainGain, 0.0, 1.0);
    // A sustain below -24 dB is a decay all the way to silence. The S-DSP
    // decay phase is limited to a 0.5 s time constant, so the decay phase
    // stops at full level and the sustain rate carries the whole decay.
    const bool silentSustain = gain < 1.0 / 16.0;
    const int sustainLevel =
        silentSustain || gain >= 1.0
            ? 7
            : std::clamp(
                  static_cast<int>(std::lround(gain * 8.0)) - 1,
                  0,
                  7
              );

    // Sustain rate 0 holds the level until key-off.
    int sustainRate = 0;
    if (silentSustain) {
        sustainRate = nearestRate(decayPeriod, 1, 31);
    }

    envelope.adsr1 = 0x80 | (decayRate << 4) | attackRate;
    envelope.adsr2 = (sustainLevel << 5) | sustainRate;
    return envelope;
}

std::uint8_t sf2ReleaseToGainCode(double releaseSeconds) {
    // Releases shorter than this are inaudible as envelopes; the key-off
    // release is faster than any of them.
    constexpr double kMinimumReleaseSeconds = 0.02;
    if (releaseSeconds < kMinimumReleaseSeconds) {
        return 0;
    }
    // GAIN mode 5 is exponential decrease: the level falls by 1/256 per
    // period, so the time constant is 256 periods, matched to tsf's curve.
    const double wantedPeriod =
        releaseSeconds * kSDspSampleRate / (256.0 * kTsfNeperRange);
    int best = 1;
    double bestError = std::numeric_limits<double>::max();
    for (int rate = 1; rate <= 31; ++rate) {
        const double error = std::abs(
            std::log(static_cast<double>(
                kCounterPeriods[static_cast<std::size_t>(rate)]
            )) -
            std::log(std::max(wantedPeriod, 1.0))
        );
        if (error < bestError) {
            bestError = error;
            best = rate;
        }
    }
    return static_cast<std::uint8_t>((5 << 5) | best);
}

void sf2PanToChannelGains(double pan, double& left, double& right) {
    const double clamped = std::clamp(pan, -0.5, 0.5);
    left = std::sqrt(std::max(0.0, 0.5 - clamped));
    right = std::sqrt(std::max(0.0, 0.5 + clamped));
}

int requiredSampleRate(
    int sourceRate,
    double maxPlaybackRatio,
    int maxRate,
    int minRate
) {
    if (sourceRate <= 0) {
        return maxRate;
    }
    const double ratio = std::max(maxPlaybackRatio, 1e-6);
    const double sourceNyquist = sourceRate / 2.0;
    const double band = std::min(
        sourceNyquist,
        kOutputBandHz / ratio
    );
    // The cutoff is 0.45 of the target rate, so the target rate is the band
    // divided by 0.45, rounded up to 100 Hz.
    const double wanted = std::ceil(band / 0.45 / 100.0) * 100.0;
    const int limit = std::min(sourceRate, maxRate);
    const int rate = static_cast<int>(
        std::min(wanted, static_cast<double>(limit))
    );
    return std::max(std::min(minRate, limit), rate);
}

std::vector<std::int16_t> resampleLowpass(
    const std::vector<std::int16_t>& input,
    int sourceRate,
    int targetRate
) {
    if (input.empty() || sourceRate <= 0 || targetRate <= 0 ||
        targetRate == sourceRate) {
        return input;
    }
    const double step =
        static_cast<double>(sourceRate) /
        static_cast<double>(targetRate);
    const double cutoff =
        0.45 * static_cast<double>(targetRate) /
        static_cast<double>(sourceRate);
    const double halfWidth = 24.0 * std::max(1.0, step);
    const std::size_t outputCount =
        static_cast<std::size_t>(std::llround(
            static_cast<double>(input.size()) /
            step
        ));

    // The taps of one output are one frame apart, so each trig argument of
    // the kernel moves by a fixed angle per tap. Each argument's sine and
    // cosine are computed once per output and then advanced by rotation.
    const Rotor sincSteps = stepRotor(std::numbers::pi * 2.0 * cutoff);
    const Rotor windowSteps = stepRotor(std::numbers::pi / halfWidth);
    const Rotor window2Steps = stepRotor(2.0 * std::numbers::pi / halfWidth);

    std::vector<std::int16_t> output(outputCount);
    const auto last = static_cast<std::ptrdiff_t>(input.size()) - 1;
    for (std::size_t index = 0; index < outputCount; ++index) {
        const double center = static_cast<double>(index) * step;
        const auto first = static_cast<std::ptrdiff_t>(
            std::ceil(center - halfWidth)
        );
        const auto stop = static_cast<std::ptrdiff_t>(
            std::floor(center + halfWidth)
        );
        const double firstDistance =
            static_cast<double>(first) - center;
        Rotor sinc = sincSteps.startingAt(
            std::numbers::pi * 2.0 * cutoff * firstDistance
        );
        Rotor windowCos = windowSteps.startingAt(
            std::numbers::pi * firstDistance / halfWidth
        );
        Rotor windowCos2 = window2Steps.startingAt(
            2.0 * std::numbers::pi * firstDistance / halfWidth
        );
        double sum = 0.0;
        double weightSum = 0.0;
        for (std::ptrdiff_t tap = first; tap <= stop; ++tap) {
            const double distance =
                static_cast<double>(tap) - center;
            const double argument = 2.0 * cutoff * distance;
            const double sincValue =
                std::abs(argument) < 1e-12
                    ? 1.0
                    : sinc.sine / (std::numbers::pi * argument);
            const double window =
                0.42 +
                0.5 * windowCos.cosine +
                0.08 * windowCos2.cosine;
            const double weight =
                2.0 * cutoff *
                sincValue *
                window;
            const std::ptrdiff_t clamped =
                std::clamp<std::ptrdiff_t>(tap, 0, last);
            sum += weight *
                   static_cast<double>(input[
                       static_cast<std::size_t>(clamped)
                   ]);
            weightSum += weight;
            sinc.advance();
            windowCos.advance();
            windowCos2.advance();
        }
        output[index] = roundToSample(
            weightSum != 0.0 ? sum / weightSum : 0.0
        );
    }
    return output;
}

namespace {

struct SmartTrimParameters {
    double endThresholdDb = 0.0;
    double fadeSeconds = 0.0;
    double minimumSeconds = 0.0;
};

constexpr std::array<SmartTrimParameters, 3> kSmartTrimLevels = {{
    {.endThresholdDb = -50.0, .fadeSeconds = 0.040, .minimumSeconds = 0.010},
    {.endThresholdDb = -40.0, .fadeSeconds = 0.030, .minimumSeconds = 0.005},
    {.endThresholdDb = -30.0, .fadeSeconds = 0.015, .minimumSeconds = 0.003},
}};

} // namespace

std::vector<std::int16_t> smartTrimOneShot(
    const std::vector<std::int16_t>& pcm,
    int sourceRate,
    SmartTrimLevel level
) {
    // Lead: silence is anything under about -60 dBFS (33 of 32768 LSB). A
    // millisecond before the first audible frame is kept so the attack is
    // not clipped.
    constexpr int kLeadSilenceLsb = 33;
    constexpr double kLeadPreRollSeconds = 0.001;
    // End: the envelope is the RMS of 10 ms windows. The sample ends after the
    // last window above the level's threshold below the peak window.
    constexpr double kEnvelopeWindowSeconds = 0.010;
    const SmartTrimParameters& parameters =
        kSmartTrimLevels[static_cast<std::size_t>(level)];

    if (pcm.empty() || sourceRate <= 0) {
        return pcm;
    }
    const auto framesIn = [&](double seconds) {
        return static_cast<std::size_t>(
            std::max(0.0, std::round(seconds * sourceRate))
        );
    };

    std::size_t start = 0;
    while (start < pcm.size() &&
           std::abs(static_cast<int>(pcm[start])) < kLeadSilenceLsb) {
        ++start;
    }
    if (start == pcm.size()) {
        start = 0;
    }
    start -= std::min(start, framesIn(kLeadPreRollSeconds));

    const std::size_t window =
        std::max<std::size_t>(1, framesIn(kEnvelopeWindowSeconds));
    const std::size_t windowCount = (pcm.size() + window - 1) / window;
    std::vector<double> envelope(windowCount, 0.0);
    double peak = 0.0;
    for (std::size_t index = 0; index < windowCount; ++index) {
        const std::size_t begin = index * window;
        const std::size_t finish = std::min(pcm.size(), begin + window);
        double energy = 0.0;
        for (std::size_t frame = begin; frame < finish; ++frame) {
            const double value = pcm[frame];
            energy += value * value;
        }
        envelope[index] =
            std::sqrt(energy / static_cast<double>(finish - begin));
        peak = std::max(peak, envelope[index]);
    }
    if (peak <= 0.0) {
        return pcm;
    }
    const double threshold =
        peak * std::pow(10.0, parameters.endThresholdDb / 20.0);
    std::size_t lastAudible = 0;
    for (std::size_t index = windowCount; index > 0; --index) {
        if (envelope[index - 1] >= threshold) {
            lastAudible = index;
            break;
        }
    }

    const std::size_t minimumKeep =
        std::max<std::size_t>(1, framesIn(parameters.minimumSeconds));
    const std::size_t end = std::min(
        pcm.size(),
        std::max(lastAudible * window, start + minimumKeep)
    );

    std::vector<std::int16_t> trimmed(
        pcm.begin() + static_cast<std::ptrdiff_t>(start),
        pcm.begin() + static_cast<std::ptrdiff_t>(end)
    );
    const std::size_t fade =
        std::min(trimmed.size(), framesIn(parameters.fadeSeconds));
    for (std::size_t offset = 0; offset < fade; ++offset) {
        const std::size_t index = trimmed.size() - fade + offset;
        const double gain =
            static_cast<double>(fade - offset - 1) /
            static_cast<double>(fade);
        trimmed[index] = roundToSample(trimmed[index] * gain);
    }
    return trimmed;
}

PcmSample conditionNativeSample(
    const std::vector<std::int16_t>& pcm,
    int sourceRate,
    const SourceLoop& loop,
    int targetRate,
    int rootKey
) {
    PcmSample sample;
    sample.basePitch = rootKey;

    // A loop is played as a repeating block of whole 16-sample BRR blocks.
    // Rounding the loop to block boundaries would change its period (a
    // 51-sample loop would become 32 samples, a full octave error), so the
    // stored rate is chosen to make the loop an exact multiple of 16 samples.
    // The rate is at most `targetRate`, so the band limit still holds.
    const std::size_t loopLength =
        loop.loop && loop.end > loop.start
            ? loop.end - loop.start
            : 0;
    // A loop of `blocks` whole blocks at `rate` lasts kBlock * blocks / rate,
    // which must equal one source cycle. The rate is kept at or below both
    // the target and the source, so the period is never rounded.
    int rate = targetRate;
    std::size_t blocks = 0;
    if (loopLength >= kBlock && sourceRate > 0 &&
        loop.end <= pcm.size()) {
        const double cap = static_cast<double>(
            std::min(targetRate, sourceRate)
        );
        blocks = std::max<std::size_t>(
            1,
            static_cast<std::size_t>(
                cap * static_cast<double>(loopLength) /
                (static_cast<double>(kBlock) * sourceRate)
            )
        );
        rate = static_cast<int>(std::llround(
            static_cast<double>(kBlock * blocks) * sourceRate /
            static_cast<double>(loopLength)
        ));
    }
    sample.sampleRate = rate;

    // A loop shorter than one block can't be stored as it is. Its cycle is
    // repeated until the loop is whole blocks, and the result is stored at the
    // source rate, so the period and pitch are unchanged.
    if (loopLength > 0 && loopLength < kBlock && sourceRate > 0 &&
        loop.end <= pcm.size()) {
        const std::size_t cycles =
            kBlock / std::gcd(loopLength, kBlock);
        const std::size_t period = cycles * loopLength;
        const std::size_t start = ceilToBlock(loop.start);
        const auto cycleFrame = [&](std::size_t fromLoopStart) {
            return pcm[loop.start + fromLoopStart % loopLength];
        };
        std::vector<std::int16_t> data(start + period);
        for (std::size_t index = 0; index < start; ++index) {
            data[index] = index < pcm.size()
                ? pcm[index]
                : cycleFrame(index - loop.start);
        }
        for (std::size_t index = 0; index < period; ++index) {
            data[start + index] =
                cycleFrame(start - loop.start + index);
        }
        sample.sampleRate = sourceRate;
        sample.loop = true;
        sample.loopStartSample = static_cast<int>(start);
        sample.samples = std::move(data);
        return sample;
    }

    std::vector<std::int16_t> data =
        resampleLowpass(pcm, sourceRate, rate);
    const double scale =
        sourceRate > 0
            ? static_cast<double>(rate) / sourceRate
            : 1.0;

    if (blocks > 0) {
        const std::size_t period = kBlock * blocks;
        const double loopStartExact =
            static_cast<double>(loop.start) * scale;
        const auto loopStart = static_cast<std::size_t>(
            std::llround(loopStartExact)
        );
        const std::size_t start = ceilToBlock(loopStart);
        if (loopStart + period <= data.size()) {
            // Repeat the loop cycle with the same phase, so the wrap from the
            // last loop sample back to the first one is continuous.
            std::vector<std::int16_t> body(period);
            for (std::size_t index = 0; index < period; ++index) {
                body[index] = data[
                    loopStart +
                    (start - loopStart + index) % period
                ];
            }
            data.resize(start);
            data.insert(data.end(), body.begin(), body.end());
            sample.loop = true;
            sample.loopStartSample = static_cast<int>(start);
            sample.samples = std::move(data);
            return sample;
        }
    }

    std::size_t last = 0;
    for (std::size_t index = data.size(); index > 0; --index) {
        if (std::abs(static_cast<int>(data[index - 1])) >=
            kSilenceThreshold) {
            last = index;
            break;
        }
    }
    const std::size_t keep = std::min(
        data.size(),
        std::max(kBlock, last + kBlock)
    );
    data.resize(keep);
    const std::size_t fade = std::min(kOneShotFade, data.size());
    for (std::size_t offset = 0; offset < fade; ++offset) {
        const std::size_t index = data.size() - fade + offset;
        const double gain =
            static_cast<double>(fade - offset) /
            static_cast<double>(fade + 1);
        data[index] = roundToSample(data[index] * gain);
    }
    data.resize(ceilToBlock(data.size()), 0);
    sample.loop = false;
    sample.loopStartSample = 0;
    sample.samples = std::move(data);
    return sample;
}

} // namespace midi2spc
