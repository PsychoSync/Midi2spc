#include "midi2spc/SDspModel.h"
#include "midi2spc/Parallel.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <limits>

namespace midi2spc {
namespace {

constexpr std::int64_t kReleaseTailSamples = 160'000;
// Output length estimates for a voice that is released (its note plus a short
// release) and one that is held to the end of the render.
constexpr std::int64_t kExpectedReleaseSamples = 4'096;
constexpr std::int64_t kExpectedHoldSamples = 65'536;

std::uint16_t lfsrStep(std::uint16_t noise) {
    // Taps: bits 0 and 1 feed bit 14; the register never sets bit 15.
    const auto feedback = static_cast<std::uint16_t>(
        ((noise >> 1) ^ noise) & 1U
    );
    return static_cast<std::uint16_t>((feedback << 14) | (noise >> 1));
}

std::int16_t noiseValue(std::uint16_t noise) {
    return static_cast<std::int16_t>(
        static_cast<std::uint16_t>(noise << 1)
    );
}

// Normalized autocorrelation at the given lags of a mean-removed signal.
std::vector<double> autocorrelation(
    const std::vector<double>& signal,
    const std::vector<std::size_t>& lags
) {
    std::vector<double> result(lags.size(), 0.0);
    double energy = 0.0;
    for (const double value : signal) {
        energy += value * value;
    }
    if (energy <= 0.0) {
        return result;
    }
    for (std::size_t index = 0; index < lags.size(); ++index) {
        const std::size_t lag = lags[index];
        double sum = 0.0;
        for (std::size_t i = 0; i + lag < signal.size(); ++i) {
            sum += signal[i] * signal[i + lag];
        }
        result[index] = sum / energy;
    }
    return result;
}

std::vector<double> centeredPrefix(
    const std::vector<std::int16_t>& pcm,
    std::size_t count
) {
    const std::size_t used = std::min(count, pcm.size());
    double mean = 0.0;
    for (std::size_t i = 0; i < used; ++i) {
        mean += pcm[i];
    }
    mean = used > 0 ? mean / static_cast<double>(used) : 0.0;
    std::vector<double> centered(used);
    for (std::size_t i = 0; i < used; ++i) {
        centered[i] = pcm[i] - mean;
    }
    return centered;
}

bool fires(int rate, std::int64_t time) {
    if (rate <= 0 || rate > 31) {
        return false;
    }
    return time % kSDspCounterPeriods[static_cast<std::size_t>(rate)] == 0;
}

enum class EnvelopeMode { Attack, Decay, Sustain, KeyOff, GainDecay, Off };

// One envelope step, following snes_spc's run_envelope: rates fire on the
// counter, and ADSR runs unless the voice is released into GAIN mode.
void stepEnvelope(
    EnvelopeMode& mode,
    int& env,
    const MixVoice& voice,
    int gainRate,
    std::int64_t time
) {
    switch (mode) {
        case EnvelopeMode::Attack: {
            const int rate = (voice.adsr1 & 0x0F) * 2 + 1;
            if (fires(rate, time)) {
                env += rate < 31 ? 0x20 : 0x400;
            }
            if (env > 0x7FF) {
                env = 0x7FF;
                mode = EnvelopeMode::Decay;
            }
            break;
        }
        case EnvelopeMode::Decay: {
            const int rate = ((voice.adsr1 >> 4) & 0x07) * 2 + 16;
            if (fires(rate, time)) {
                env = std::max(0, env - 1 - (env >> 8));
            }
            if ((env >> 8) == (voice.adsr2 >> 5)) {
                mode = EnvelopeMode::Sustain;
            }
            break;
        }
        case EnvelopeMode::Sustain: {
            if (fires(voice.adsr2 & 0x1F, time)) {
                env = std::max(0, env - 1 - (env >> 8));
            }
            break;
        }
        case EnvelopeMode::KeyOff:
            env = std::max(0, env - 8);
            if (env == 0) {
                mode = EnvelopeMode::Off;
            }
            break;
        case EnvelopeMode::GainDecay:
            if (fires(gainRate, time)) {
                env = std::max(0, env - 1 - (env >> 8));
            }
            if (env == 0) {
                mode = EnvelopeMode::Off;
            }
            break;
        case EnvelopeMode::Off:
            break;
    }
}

} // namespace

std::vector<std::int16_t> sDspNoiseSamples(
    int noiseClock,
    std::size_t count
) {
    std::vector<std::int16_t> output(count);
    std::uint16_t noise = 0x4000;
    const bool running = noiseClock > 0 && noiseClock <= 31;
    const std::size_t period =
        running ? static_cast<std::size_t>(
                      kSDspCounterPeriods[static_cast<std::size_t>(noiseClock)])
                : count;
    // The LFSR advances at multiples of the period, and holds its value
    // in between, so each run is filled at once.
    for (std::size_t time = 0; time < count; time += period) {
        if (running) {
            noise = lfsrStep(noise);
        }
        const std::size_t end = std::min(count, time + period);
        std::fill(
            output.begin() + static_cast<std::ptrdiff_t>(time),
            output.begin() + static_cast<std::ptrdiff_t>(end),
            noiseValue(noise)
        );
    }
    return output;
}

int chooseNoiseClock(const std::vector<std::int16_t>& pcm32k) {
    constexpr std::size_t window = 8192;
    const std::vector<std::size_t> lags = {1, 2, 3, 4, 6, 8, 12, 16, 24, 32};
    const std::vector<double> target =
        autocorrelation(centeredPrefix(pcm32k, window), lags);

    int bestClock = 31;
    double bestError = std::numeric_limits<double>::max();
    for (int clock = 1; clock <= 31; ++clock) {
        const std::vector<double> candidate = autocorrelation(
            centeredPrefix(sDspNoiseSamples(clock, window), window),
            lags
        );
        double error = 0.0;
        for (std::size_t index = 0; index < lags.size(); ++index) {
            const double difference = target[index] - candidate[index];
            error += difference * difference;
        }
        // Ties favor the faster clock, which is the closer match to white noise.
        if (error <= bestError) {
            bestError = error;
            bestClock = clock;
        }
    }
    return bestClock;
}

bool looksLikeNoise(const std::vector<std::int16_t>& pcm32k) {
    if (pcm32k.size() < 2048) {
        return false;
    }
    const std::vector<double> centered = centeredPrefix(pcm32k, 16'384);
    double energy = 0.0;
    for (const double value : centered) {
        energy += value * value;
    }
    if (energy <= 0.0) {
        return false;
    }
    std::vector<std::size_t> lags;
    for (std::size_t lag = 8; lag <= 512; ++lag) {
        lags.push_back(lag);
    }
    // Band-limited white noise keeps |r| near zero at every lag, while any
    // tone or looped waveform shows a peak at its period.
    const std::vector<double> correlation =
        autocorrelation(centered, lags);
    return std::all_of(
        correlation.begin(),
        correlation.end(),
        [](double value) { return std::abs(value) < 0.12; }
    );
}

std::vector<std::int16_t> decodeBrrSamples(
    const std::vector<std::uint8_t>& bytes
) {
    std::vector<std::int16_t> decoded;
    decoded.reserve(bytes.size() / 9 * 16);
    int previous = 0;
    int beforePrevious = 0;
    for (std::size_t block = 0; block + 9 <= bytes.size(); block += 9) {
        const int header = bytes[block];
        const int shift = header >> 4;
        const int filter = (header >> 2) & 3;
        for (int index = 0; index < 16; ++index) {
            const std::uint8_t byte = bytes[block + 1 + index / 2];
            const int raw = index % 2 == 0 ? byte >> 4 : byte & 0x0F;
            const int nibble = raw >= 8 ? raw - 16 : raw;
            int s = (nibble * (1 << shift)) >> 1;
            const int p1 = previous;
            const int p2 = beforePrevious >> 1;
            if (filter == 1) {
                s += p1 >> 1;
                s += (-p1) >> 5;
            } else if (filter == 2) {
                s += p1 - p2 + (p2 >> 4) + ((p1 * -3) >> 6);
            } else if (filter == 3) {
                s += p1 - p2 + ((p1 * -13) >> 7) + ((p2 * 3) >> 4);
            }
            s = std::clamp(s, -32'768, 32'767);
            const auto value = static_cast<std::int16_t>(s * 2);
            decoded.push_back(value);
            beforePrevious = previous;
            previous = value;
        }
    }
    return decoded;
}

namespace {

// One voice's contribution: its first output sample and its per-channel
// samples from there on. A voice only writes its own time range, so voices can
// be rendered in parallel and summed afterwards in voice order.
struct RenderedVoice {
    std::int64_t start = 0;
    std::vector<float> left;
    std::vector<float> right;
};

// Expected output length of a voice: its note plus a short release. The
// estimate sizes buffers and batches only. Output is never cut to it.
std::size_t expectedVoiceLength(const MixVoice& voice, std::int64_t total) {
    if (voice.onSample >= total) {
        return 0;
    }
    const std::int64_t available = total - voice.onSample;
    const std::int64_t expected =
        voice.offSample >= 0
            ? std::max<std::int64_t>(0, voice.offSample - voice.onSample) +
                  kExpectedReleaseSamples
            : kExpectedHoldSamples;
    return static_cast<std::size_t>(std::min(available, expected));
}

// Fills `rendered`, reusing its storage from earlier voices.
void renderVoice(
    const MixVoice& voice,
    const std::vector<std::int16_t>& noiseTable,
    std::int64_t total,
    RenderedVoice& rendered
) {
    rendered.start = 0;
    rendered.left.clear();
    rendered.right.clear();
    if (voice.onSample >= total) {
        return;
    }
    rendered.start = voice.onSample;
    // Written by index, not push_back, which is a call per sample. The
    // buffers grow if a voice runs past its estimate.
    const std::size_t estimate = expectedVoiceLength(voice, total);
    rendered.left.resize(estimate);
    rendered.right.resize(estimate);
    std::size_t count = 0;
    EnvelopeMode mode = (voice.adsr1 & 0x80) != 0
                            ? EnvelopeMode::Attack
                            : EnvelopeMode::Sustain;
    int env = (voice.adsr1 & 0x80) != 0 ? 0 : 0x7FF;
    const int gainRate = voice.releaseGain & 0x1F;
    const bool noiseVoice = voice.noise;
    static const std::vector<std::int16_t> emptyPcm;
    const std::vector<std::int16_t>& pcm =
        voice.pcm != nullptr ? *voice.pcm : emptyPcm;
    const auto loopLength =
        static_cast<double>(voice.loopEnd - voice.loopStart);
    double position = static_cast<double>(voice.startFrame);
    bool released = false;
    const auto pcmSize = static_cast<double>(pcm.size());

    for (std::int64_t time = voice.onSample; time < total; ++time) {
        if (!released && voice.offSample >= 0 &&
            time >= voice.offSample) {
            released = true;
            if (voice.releaseGain != 0) {
                mode = EnvelopeMode::GainDecay;
            } else {
                mode = EnvelopeMode::KeyOff;
            }
        }
        stepEnvelope(mode, env, voice, gainRate, time);
        if (mode == EnvelopeMode::Off) {
            break;
        }

        double value = 0.0;
        if (noiseVoice) {
            value = noiseTable[static_cast<std::size_t>(time)];
        } else {
            if (voice.loop && voice.loopEnd > voice.loopStart) {
                while (position >= static_cast<double>(voice.loopEnd)) {
                    position -= loopLength;
                }
            }
            if (position >= pcmSize) {
                break;
            }
            const auto index = static_cast<std::size_t>(position);
            const double fraction = position - static_cast<double>(index);
            const double first = pcm[index];
            std::size_t nextIndex = index + 1;
            if (voice.loop && voice.loopEnd > voice.loopStart &&
                nextIndex >= voice.loopEnd) {
                nextIndex = voice.loopStart;
            }
            const double second =
                nextIndex < pcm.size()
                    ? pcm[nextIndex]
                    : first;
            value = first + (second - first) * fraction;
            position += voice.step;
        }

        const double output = value * env / 2048.0;
        if (count == rendered.left.size()) {
            const std::size_t grown = std::max<std::size_t>(2 * count, 1024);
            rendered.left.resize(grown);
            rendered.right.resize(grown);
        }
        rendered.left[count] = static_cast<float>(
            output * voice.volumeLeft / 128.0
        );
        rendered.right[count] = static_cast<float>(
            output * voice.volumeRight / 128.0
        );
        ++count;
    }
    rendered.left.resize(count);
    rendered.right.resize(count);
}

} // namespace

double simulateMixPeak(
    const std::vector<MixVoice>& voices,
    int noiseClock,
    std::int64_t outputSamples
) {
    const std::int64_t total = outputSamples + kReleaseTailSamples;
    const auto length = static_cast<std::size_t>(total);
    bool anyNoise = false;
    for (const MixVoice& voice : voices) {
        anyNoise = anyNoise || voice.noise;
    }
    const std::vector<std::int16_t> noiseTable =
        anyNoise ? sDspNoiseSamples(noiseClock, length)
                 : std::vector<std::int16_t>();

    std::vector<float> mixLeft(length, 0.0F);
    std::vector<float> mixRight(length, 0.0F);
    // Voices render in parallel in batches, into buffers reused across
    // batches. Each batch is then summed in voice order, one block of output
    // time at a time so the mix stays in cache. Every output sample still gets
    // the same additions in the same order as a serial pass, so the result is
    // identical. A batch ends at a voice count or a sample budget, which bound
    // its memory.
    constexpr std::size_t maxBatch = 256;
    constexpr std::int64_t batchSampleBudget = 4'000'000;
    constexpr std::size_t sumBlock = 16'384;
    std::vector<RenderedVoice> rendered;
    std::size_t first = 0;
    while (first < voices.size()) {
        std::size_t count = 0;
        std::int64_t budget = 0;
        while (first + count < voices.size() && count < maxBatch) {
            const auto expected = static_cast<std::int64_t>(
                expectedVoiceLength(voices[first + count], total)
            );
            if (count > 0 && budget + expected > batchSampleBudget) {
                break;
            }
            budget += expected;
            ++count;
        }
        if (rendered.size() < count) {
            rendered.resize(count);
        }
        parallelFor(count, true, 0, [&](std::size_t slot) {
            renderVoice(
                voices[first + slot],
                noiseTable,
                total,
                rendered[slot]
            );
        });
        for (std::size_t blockStart = 0;
             blockStart < length;
             blockStart += sumBlock) {
            const std::size_t blockEnd =
                std::min(length, blockStart + sumBlock);
            for (std::size_t slot = 0; slot < count; ++slot) {
                const RenderedVoice& voice = rendered[slot];
                const auto voiceStart =
                    static_cast<std::size_t>(voice.start);
                const std::size_t voiceEnd =
                    voiceStart + voice.left.size();
                const std::size_t from =
                    std::max(voiceStart, blockStart);
                const std::size_t to = std::min(voiceEnd, blockEnd);
                for (std::size_t index = from; index < to; ++index) {
                    mixLeft[index] += voice.left[index - voiceStart];
                    mixRight[index] += voice.right[index - voiceStart];
                }
            }
        }
        first += count;
    }

    // Exact: every value is a float, so the max is the same in float.
    float peak = 0.0F;
    for (std::size_t index = 0; index < length; ++index) {
        peak = std::max(peak, std::abs(mixLeft[index]));
        peak = std::max(peak, std::abs(mixRight[index]));
    }
    // The master volume is 127/128 of full scale.
    return static_cast<double>(peak) / 32'768.0 * (127.0 / 128.0);
}

} // namespace midi2spc
