#include "midi2spc/SpcCompiler.h"
#include "midi2spc/ProceduralSynth.h"

#include "midi2spc/SampleConditioning.h"
#include "midi2spc/Parallel.h"
#include "midi2spc/SampleCountReducer.h"
#include "midi2spc/SoundFontCache.h"
#include "midi2spc/SDspModel.h"
#include "midi2spc/SequenceCompactor.h"
#include "midi2spc/SoundFontBank.h"
#include "midi2spc/SpcSequenceEncoder.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

namespace midi2spc {
namespace {

constexpr std::size_t spcFileSize = 66'048;
// The sample directory starts at $0200, outside page 1: the SPC700 hardware
// stack grows down from $01FF, so a directory there would be overwritten by
// return addresses. It holds up to 256 entries ($0200-$05FF).
constexpr std::uint16_t directoryAddress = 0x0200;

struct SampleKey {
    bool baked = false;
    int value = 0;

    bool operator<(const SampleKey& other) const {
        return std::tie(baked, value) <
               std::tie(other.baked, other.value);
    }
};

struct SampleEntry {
    SampleKey key;
    PcmSample pcm;
    BrrSample brr;
    std::uint16_t address = 0;
    int srcn = 0;
    bool preEncoded = false;
    bool fixedPercussionPitch = false;
    // Set for SoundFont samples taken from the bank's native sample data.
    int nativeGroup = -1;
    int fineTuning256 = 0;
    int subtuning = 0;
    int gain = 0;
    int adsr1 = 0x8F;
    int adsr2 = 0xE0;
    bool hardwareNoise = false;
    // Target rate the native PCM was last built at; with the group and the
    // kept frames, it keys the SoundFont cache.
    int nativeRate = 0;
    // The BRR is already final (from the cache), so no encode is needed.
    bool brrReady = false;
    // Procedural sample: programs with the same wave share one BRR copy and
    // one directory slot. Index of the first entry with this wave, or -1.
    int brrShare = -1;
    bool procedural = false;
    bool proceduralEcho = false;
    // Tracker samples: a note played from this sample sends it through the
    // S-DSP echo.
    bool echoSend = false;
    int vibratoStep = 0;
    // Embedded (tracker) samples. embeddedEntry is the index into
    // SongIR::embedded_samples. An alias (aliasBase >= 0) owns no BRR bytes:
    // it starts at block aliasBlock of the store at aliasBase, and loops with it.
    int embeddedEntry = -1;
    int aliasBase = -1;
    int aliasBlock = 0;
    // Stores only: the blocks that 9xx aliases start decoding at. They are
    // encoded with filter 0 (see BrrEncoder::encode).
    std::vector<int> keyOnBlocks;
};

// One SoundFont span with the tuning and envelope of the zone that uses it.
struct NativeSampleGroup {
    Sf2SampleSpan span;
    int fineTuning256 = 0;
    int adsr1 = 0x8F;
    int adsr2 = 0xE0;
    // Index of the SoundFont sample the span holds, or -1 when unknown.
    int sampleIndex = -1;
    double maxPlaybackRatio = 0.0;
    // Source frames the group's longest note needs, including its release
    // at the playback ratio it uses. One-shots are cropped to this length.
    double neededSourceFrames = 0.0;
    bool usedByPercussion = false;
    // Noise-like sample played by the S-DSP noise generator, not BRR.
    bool hardwareNoise = false;
    // One-shot whose source was smart-trimmed before the crop.
    bool smartTrimmed = false;
    // Voice level for the noise generator: the source's RMS relative to the
    // full-scale S-DSP noise, so a quiet hi-hat stays quiet.
    double noiseLevel = 1.0;
    std::vector<std::int16_t> pcm;
};

// RMS of the mean-removed signal, in the same units as the input.
double centeredRms(const std::vector<std::int16_t>& pcm) {
    if (pcm.empty()) {
        return 0.0;
    }
    double mean = 0.0;
    for (const std::int16_t sample : pcm) {
        mean += sample;
    }
    mean /= static_cast<double>(pcm.size());
    double energy = 0.0;
    for (const std::int16_t sample : pcm) {
        const double centered = sample - mean;
        energy += centered * centered;
    }
    return std::sqrt(energy / static_cast<double>(pcm.size()));
}

// RMS of the S-DSP noise voice at full envelope and volume. One full LFSR
// cycle visits every state, so the RMS does not depend on the noise clock.
double sDspNoiseFullScaleRms() {
    const std::vector<std::int16_t> cycle = sDspNoiseSamples(31, 32'767);
    double energy = 0.0;
    for (const std::int16_t sample : cycle) {
        energy += static_cast<double>(sample) * sample;
    }
    return std::sqrt(energy / static_cast<double>(cycle.size()));
}

// Identity offset for native SoundFont samples in SampleIdentity, far above
// any MIDI key or GM program so it never collides with another sample.
constexpr int nativeSoundFontKeyBase = 100'000;


struct SequenceEvent {
    std::int64_t tick = 0;
    double milliseconds = 0.0;
    bool noteOn = false;
    bool slide = false;
    double slideSemitones = 0.0;
    AllocatedVoice voice;
    std::size_t sampleIndex = 0;
    // Set for SoundFont notes played from native sample data.
    int encodedPitch = -1;
    // Channel volumes as fractions of the velocity. SoundFont notes use the
    // zone pan with tsf's equal-power law; other notes are centered.
    double levelLeft = 1.0;
    double levelRight = 1.0;
    // GAIN code that replaces the key-off release, or 0 for key-off.
    int releaseGain = 0;
};

PcmSample buildNativeSample(
    const NativeSampleGroup& group,
    int targetRate,
    int priority
) {
    SourceLoop loop;
    loop.loop = group.span.loopEnd > group.span.loopStart;
    if (loop.loop) {
        loop.start = group.span.loopStart - group.span.start;
        loop.end = group.span.loopEnd - group.span.start;
    }
    PcmSample pcm = conditionNativeSample(
        group.pcm,
        group.span.sourceRate,
        loop,
        targetRate,
        group.span.rootKey
    );
    pcm.priority = priority;
    return pcm;
}

// The rate cap (Hz, 0 for none) on a voice: its track's cap for a melodic
// note, its drum note's cap for a percussion note.
int voiceRateCap(const OptimizerConfig& config, const AllocatedVoice& voice) {
    const auto& caps = voice.isPercussion
                           ? config.drumSampleRateCaps
                           : config.trackSampleRateCaps;
    const int key = voice.isPercussion ? voice.pitch : voice.trackIndex;
    const auto found = caps.find(key);
    return found != caps.end() && found->second > 0 ? found->second : 0;
}

// Lowers a PCM sample to `cap` Hz when that is below its rate. Loops and
// one-shot ends are conditioned as the SoundFont samples are.
PcmSample capSampleRate(PcmSample pcm, int cap) {
    if (cap <= 0 || cap >= pcm.sampleRate || pcm.samples.empty()) {
        return pcm;
    }
    SourceLoop loop;
    loop.loop = pcm.loop && pcm.loopStartSample >= 0 &&
                static_cast<std::size_t>(pcm.loopStartSample) <
                    pcm.samples.size();
    if (loop.loop) {
        loop.start = static_cast<std::size_t>(pcm.loopStartSample);
        loop.end = pcm.samples.size();
    }
    const int priority = pcm.priority;
    PcmSample capped = conditionNativeSample(
        pcm.samples,
        pcm.sampleRate,
        loop,
        cap,
        pcm.basePitch
    );
    capped.priority = priority;
    return capped;
}

// Whether a bundled BRR sample loops: the loop flag of its final block.
bool bundledLoops(const BrrSample& bundled) {
    return !bundled.bytes.empty() &&
           (bundled.bytes[bundled.bytes.size() - 9] & 0x02) != 0;
}

// A bundled BRR sample as PCM at its own rate, with its loop as the BRR
// header states it.
PcmSample bundledPcm(const BrrSample& bundled) {
    PcmSample pcm;
    pcm.sampleRate = bundled.sampleRate;
    pcm.basePitch = bundled.basePitch;
    pcm.loop = bundledLoops(bundled);
    pcm.loopStartSample = bundled.loopStartBlock * 16;
    pcm.samples = decodeBrrSamples(bundled.bytes);
    return pcm;
}


double bpmAtTick(const SongIR& song, std::int64_t tick) {
    double bpm = 120.0;
    for (const TempoEvent& tempo : song.tempo_events) {
        if (tempo.tick > tick) {
            break;
        }
        bpm = tempo.bpm > 0.0 ? tempo.bpm : bpm;
    }
    return bpm;
}

// S-DSP GAIN code for a tracker fade: exponential decrease (mode 01 under the
// GAIN mode bit), at the counter rate whose period brings the decay in line
// with the tracker's fade. fadeTicks is the time for the level to fall from
// full to 1/256: a fade of releaseGain/256 per tick gives 256 / releaseGain
// ticks, and a fitted envelope tail gives its own. An exponential decrease
// (level -= level / 256 per period) reaches 1/256 in about 1419 periods.
int trackerReleaseGainCode(double fadeTicks, double tickMilliseconds) {
    constexpr double kSamplesPerMillisecond = 32.0;
    constexpr double kPeriodsToQuiet = 1419.0;
    constexpr int kExponentialDecrease = 0x80 | (1 << 5);
    const double fadeSamples =
        fadeTicks * tickMilliseconds * kSamplesPerMillisecond;
    const double targetPeriod = std::max(1.0, fadeSamples / kPeriodsToQuiet);
    int bestRate = 1;
    double bestDistance = std::numeric_limits<double>::max();
    for (int rate = 1; rate < 32; ++rate) {
        const double distance = std::abs(
            std::log(static_cast<double>(kSDspCounterPeriods[
                static_cast<std::size_t>(rate)])) -
            std::log(targetPeriod)
        );
        if (distance < bestDistance) {
            bestDistance = distance;
            bestRate = rate;
        }
    }
    return kExponentialDecrease | bestRate;
}

double ticksToMilliseconds(
    const SongIR& song,
    std::int64_t tick
) {
    double milliseconds = 0.0;
    std::int64_t currentTick = 0;
    double currentBpm = 120.0;
    for (const TempoEvent& tempo : song.tempo_events) {
        const std::int64_t eventTick =
            std::min(tick, tempo.tick);
        if (eventTick > currentTick) {
            milliseconds +=
                static_cast<double>(eventTick - currentTick) *
                60'000.0 /
                (currentBpm *
                 static_cast<double>(
                     std::max(1, song.ticks_per_quarter_note)
                 ));
            currentTick = eventTick;
        }
        if (tempo.tick > tick) {
            break;
        }
        currentBpm = tempo.bpm > 0.0 ? tempo.bpm : currentBpm;
    }
    if (tick > currentTick) {
        milliseconds +=
            static_cast<double>(tick - currentTick) *
            60'000.0 /
            (currentBpm *
             static_cast<double>(
                 std::max(1, song.ticks_per_quarter_note)
             ));
    }
    return milliseconds;
}

PcmSample bakeChord(
    const SampleBank& bank,
    const MergedSampleRecipe& recipe
) {
    std::vector<PcmSample> layers;
    layers.reserve(recipe.intervalSemitones.size());
    std::size_t frameCount = std::numeric_limits<std::size_t>::max();
    for (const int interval : recipe.intervalSemitones) {
        PcmSample layer =
            bank.sourceForPitch(recipe.rootPitch + interval);
        frameCount = std::min(frameCount, layer.samples.size());
        layers.push_back(std::move(layer));
    }

    if (layers.empty() || frameCount == 0) {
        return SampleBank::fallback(recipe.rootPitch);
    }

    PcmSample mixed;
    mixed.sampleRate = layers.front().sampleRate;
    mixed.basePitch = recipe.rootPitch;
    mixed.loop = true;
    mixed.priority = 100;
    mixed.samples.assign(frameCount, 0);

    for (const PcmSample& layer : layers) {
        for (std::size_t frame = 0;
             frame < frameCount;
             ++frame) {
            const std::size_t layerFrame =
                frame * layer.samples.size() / frameCount;
            mixed.samples[frame] =
                static_cast<std::int16_t>(std::clamp(
                    static_cast<int>(mixed.samples[frame]) +
                        layer.samples[layerFrame] /
                            static_cast<int>(layers.size()),
                    -32'768,
                    32'767
                ));
        }
    }
    return mixed;
}

int allocatedPeakPolyphony(
    const std::vector<AllocatedVoice>& allocations
) {
    std::vector<std::pair<std::int64_t, int>> events;
    events.reserve(allocations.size() * 2);
    for (const AllocatedVoice& voice : allocations) {
        if (voice.durationTicks <= 0) {
            continue;
        }
        events.emplace_back(voice.startTick, 1);
        events.emplace_back(
            voice.startTick + voice.durationTicks,
            -1
        );
    }
    std::sort(
        events.begin(),
        events.end(),
        [](const auto& left, const auto& right) {
            if (left.first != right.first) {
                return left.first < right.first;
            }
            return left.second < right.second;
        }
    );
    int active = 0;
    int peak = 0;
    for (const auto& [tick, delta] : events) {
        (void)tick;
        active += delta;
        peak = std::max(peak, active);
    }
    return std::max(1, peak);
}

int scaledVoiceVolume(int value, int peakPolyphony) {
    return std::clamp(
        static_cast<int>(
            std::lround(
                static_cast<double>(
                    std::clamp(value, 0, 127)
                ) /
                static_cast<double>(
                    std::max(1, peakPolyphony)
                )
            )
        ),
        0,
        127
    );
}

// Semitones the drum octave offset shifts a percussion voice by.
int drumOctaveSemitones(
    const std::map<int, int>& octaveOffsets,
    const AllocatedVoice& voice
) {
    if (!voice.isPercussion) {
        return 0;
    }
    const auto found = octaveOffsets.find(voice.pitch);
    return found == octaveOffsets.end() ? 0 : found->second * 12;
}

void copyTag(
    std::vector<std::uint8_t>& file,
    std::size_t offset,
    std::size_t capacity,
    const std::string& text
) {
    const std::size_t length =
        std::min(capacity, text.size());
    std::copy_n(
        text.begin(),
        length,
        file.begin() + static_cast<std::ptrdiff_t>(offset)
    );
}

// Encodes one sample's PCM and applies its tuning and envelope. Hardware
// noise samples arrive pre-encoded and are left alone.
void encodeSampleEntry(SampleEntry& sample) {
    if (sample.preEncoded || sample.brrReady) {
        return;
    }
    sample.brr = BrrEncoder::encode(
        sample.pcm,
        -1,
        sample.keyOnBlocks
    );
    sample.brr.tuning = sample.fineTuning256 & 0xFF;
    sample.brr.subtuning = sample.subtuning & 0xFF;
    sample.brr.gain = sample.gain;
    sample.brr.adsr1 = sample.adsr1;
    sample.brr.adsr2 = sample.adsr2;
}

// The loop block encode() starts a looping sample at.
int brrLoopStartBlock(const PcmSample& sample) {
    const std::size_t frames = sample.samples.size();
    if (frames == 0) {
        return 0;
    }
    const std::size_t paddedFrames = (frames + 15) / 16 * 16;
    const std::size_t blockCount = paddedFrames / 16;
    const std::size_t loopFrame = std::min(
        static_cast<std::size_t>(std::max(0, sample.loopStartSample)),
        paddedFrames - 1
    );
    return static_cast<int>(std::min(loopFrame / 16, blockCount - 1));
}

// Sets the BRR fields encodeSampleEntry would set, leaving the bytes out. The
// sample's size is then known from its frame count alone.
void describeSampleEntry(SampleEntry& sample) {
    if (sample.preEncoded) {
        return;
    }
    sample.brr.sampleRate = sample.pcm.sampleRate;
    sample.brr.basePitch = sample.pcm.basePitch;
    sample.brr.priority = sample.pcm.priority;
    sample.brr.loopStartBlock = brrLoopStartBlock(sample.pcm);
    sample.brr.tuning = sample.fineTuning256 & 0xFF;
    sample.brr.subtuning = sample.subtuning & 0xFF;
    sample.brr.gain = sample.gain;
    sample.brr.adsr1 = sample.adsr1;
    sample.brr.adsr2 = sample.adsr2;
}

// BRR bytes the sample takes in ARAM. Pre-encoded data is final; anything
// else is the size encode() produces for its frames. A sample that shares
// another's BRR takes no bytes of its own.
std::size_t brrBytesOf(const SampleEntry& sample) {
    if (sample.brrShare >= 0) {
        return 0;
    }
    return sample.preEncoded
               ? sample.brr.bytes.size()
               : BrrEncoder::encodedBytes(sample.pcm.samples.size());
}

constexpr std::size_t waveformBuckets = 160;

// Peak amplitude (0..1) of each of waveformBuckets equal slices of the sample.
std::vector<float> peakWaveform(const std::vector<std::int16_t>& pcm) {
    std::vector<float> peaks;
    if (pcm.empty()) {
        return peaks;
    }
    peaks.reserve(waveformBuckets);
    for (std::size_t bucket = 0; bucket < waveformBuckets; ++bucket) {
        const std::size_t begin = bucket * pcm.size() / waveformBuckets;
        const std::size_t end = std::min(
            pcm.size(),
            std::max(begin + 1, (bucket + 1) * pcm.size() / waveformBuckets)
        );
        int peak = 0;
        for (std::size_t frame = begin; frame < end; ++frame) {
            peak = std::max(peak, std::abs(static_cast<int>(pcm[frame])));
        }
        peaks.push_back(static_cast<float>(peak / 32768.0));
    }
    return peaks;
}

std::string soundFontPresetLabel(
    const SoundFontBank& soundFont,
    int bank,
    int program
) {
    std::string name;
    for (const SoundFontPreset& preset : soundFont.presets()) {
        if (preset.bank == bank && preset.program == program) {
            name = preset.name;
            break;
        }
    }
    std::string label =
        bank == 128
            ? std::string("Percussion")
            : "Bank " + std::to_string(bank) + " · Program " +
                  std::to_string(program);
    if (!name.empty()) {
        label += " · " + name;
    }
    return label;
}

// Whether a voice plays a bundled BRR sample. A SoundFont sample assignment
// plays from the font, so its path does not count.
bool hasBundledSample(const AllocatedVoice& voice) {
    return !voice.bundledSamplePath.empty() &&
           !isSoundFontSamplePath(voice.bundledSamplePath);
}

// Sets the pitch of an embedded sample. Whole semitones move the base key. The
// rest is a signed correction of at most 50 cents, in 1/65536 semitone units
// across the BRR tuning and subtuning bytes.
void applyEmbeddedTuning(
    SampleEntry& entry,
    int rootKey,
    int sampleRate,
    double cents
) {
    const long semitones = std::lround(cents / 100.0);
    const double remainder = cents - 100.0 * static_cast<double>(semitones);
    const long units = std::lround(remainder / 100.0 * 65'536.0);
    const long high = std::clamp<long>(
        std::lround(static_cast<double>(units) / 256.0),
        -128,
        127
    );
    const long low = std::clamp<long>(units - high * 256, -128, 127);
    entry.pcm.sampleRate = sampleRate;
    entry.pcm.basePitch = rootKey - static_cast<int>(semitones);
    entry.fineTuning256 = static_cast<int>(high);
    entry.subtuning = static_cast<int>(low);
    entry.brr.sampleRate = sampleRate;
    entry.brr.basePitch = entry.pcm.basePitch;
    entry.brr.tuning = static_cast<int>(high) & 0xFF;
    entry.brr.subtuning = static_cast<int>(low) & 0xFF;
}

// The directory entry for one embedded sample path. It owns no BRR bytes: it
// plays from its store's block with the path's tuning.
// Tracker samples attack over about 6 ms (attack rate 14, ADSR on, decay and
// sustain as before). An instant attack starts a sample at full level, so a
// sample that does not begin at zero makes a click on every note.
constexpr int kTrackerAttackAdsr1 = 0x8E;

SampleEntry embeddedAliasEntry(
    const EmbeddedPath& path,
    const EmbeddedSample& sample,
    const SampleIdentity& identity
) {
    SampleEntry entry;
    entry.key = {identity.bakedChord, identity.sourceId};
    entry.embeddedEntry = path.sample;
    entry.aliasBlock = std::max(0, path.block);
    entry.preEncoded = true;
    entry.adsr1 = kTrackerAttackAdsr1;
    entry.brr.adsr1 = kTrackerAttackAdsr1;
    applyEmbeddedTuning(
        entry,
        sample.rootKey,
        sample.sampleRate,
        sample.fineCents + path.cents
    );
    return entry;
}

// Appends one encoded store per embedded sample that an alias uses, then
// points each alias at its store. Stores come after the voice entries, so
// those keep their indices.
void attachEmbeddedStores(
    std::vector<SampleEntry>& samples,
    const std::vector<EmbeddedSample>& embedded
) {
    std::map<int, std::size_t> storeOf;
    const std::size_t aliasCount = samples.size();
    for (std::size_t index = 0; index < aliasCount; ++index) {
        const int source = samples[index].embeddedEntry;
        if (source < 0 || storeOf.contains(source)) {
            continue;
        }
        const EmbeddedSample& sample =
            embedded[static_cast<std::size_t>(source)];
        SampleEntry store;
        store.key = {true, -1 - source};
        store.srcn = static_cast<int>(samples.size());
        store.adsr1 = kTrackerAttackAdsr1;
        store.pcm.samples = sample.pcm;
        store.pcm.sampleRate = sample.sampleRate;
        store.pcm.basePitch = sample.rootKey;
        store.pcm.loop = sample.loop;
        store.pcm.loopStartSample = static_cast<int>(sample.loopStart);
        store.pcm.priority = 100;
        storeOf[source] = samples.size();
        samples.push_back(std::move(store));
    }
    for (std::size_t index = 0; index < aliasCount; ++index) {
        SampleEntry& alias = samples[index];
        if (alias.embeddedEntry >= 0) {
            alias.aliasBase =
                static_cast<int>(storeOf.at(alias.embeddedEntry));
            samples[static_cast<std::size_t>(alias.aliasBase)]
                .keyOnBlocks.push_back(alias.aliasBlock);
        }
    }
}

// Placeholder BRR for a tracker song: each embedded sample becomes the universal
// tone, so the whole song's BRR is a few bytes per sample. The tone repeats once
// per 32 frames, so its stored rate is set to make that repetition land at the
// original sample's frequency for every key. Block offsets are dropped, since
// the tone has no blocks to point into.
AllocatedScore placeholderEmbeddedScore(const AllocatedScore& input) {
    AllocatedScore out = input;
    const PcmSample tone = SampleBank::universalPlaceholder();
    const double tonePeriod = static_cast<double>(tone.samples.size());
    constexpr int kMinPlaceholderRate = 1'000;
    for (EmbeddedSample& sample : out.song.embedded_samples) {
        const double loopFrames = static_cast<double>(
            sample.loop && sample.loopEnd > sample.loopStart
                ? sample.loopEnd - sample.loopStart
                : sample.pcm.size()
        );
        const double effectiveRate =
            sample.sampleRate *
            std::pow(2.0, sample.fineCents / 1200.0);
        const double wantedRate =
            effectiveRate * tonePeriod / std::max(1.0, loopFrames);
        const int rate = std::max(
            kMinPlaceholderRate,
            static_cast<int>(std::lround(wantedRate))
        );
        sample.pcm = tone.samples;
        sample.loop = true;
        sample.oneShot = false;
        sample.loopStart = 0;
        sample.loopEnd = static_cast<std::uint32_t>(sample.pcm.size());
        sample.sampleRate = rate;
        sample.fineCents = 1200.0 * std::log2(wantedRate / rate);
    }
    for (AllocatedVoice& voice : out.allocations) {
        if (const std::optional<EmbeddedPath> path =
                parseEmbeddedPath(voice.bundledSamplePath);
            path.has_value() && path->block >= 0) {
            voice.bundledSamplePath =
                formatEmbeddedPath(path->sample, -1, path->cents);
        }
    }
    return out;
}

// The valid SoundFont sample a voice is assigned. Empty for an automatic
// voice, and for an assignment whose index the font does not have.
std::optional<SoundFontSampleAssignment> soundFontAssignment(
    const SoundFontBank& soundFont,
    const AllocatedVoice& voice
) {
    if (!isSoundFontSamplePath(voice.bundledSamplePath)) {
        return std::nullopt;
    }
    const std::optional<SoundFontSampleAssignment> assignment =
        parseSoundFontSamplePath(voice.bundledSamplePath);
    if (!assignment ||
        static_cast<std::size_t>(assignment->sampleIndex) >=
            soundFont.sampleHeaders().size()) {
        return std::nullopt;
    }
    return assignment;
}

} // namespace

SpcCompiler::SpcCompiler(
    OptimizerConfig config,
    SampleBank sampleBank
)
    : config_(std::move(config)),
      sampleBank_(
          std::make_shared<const SampleBank>(
              std::move(sampleBank)
          )
      ) {}

SpcCompiler::SpcCompiler(
    OptimizerConfig config,
    std::shared_ptr<const SampleBank> sampleBank
)
    : config_(std::move(config)),
      sampleBank_(std::move(sampleBank)) {}

std::optional<std::size_t> trackerControllerAllocation(
    const std::vector<AllocatedVoice>& allocations,
    int track,
    std::int64_t tick
) {
    std::optional<std::size_t> covering;
    std::optional<std::size_t> latest;
    for (std::size_t index = 0; index < allocations.size(); ++index) {
        const AllocatedVoice& voice = allocations[index];
        if (voice.trackIndex != track || voice.startTick > tick) {
            continue;
        }
        if (!latest.has_value() ||
            voice.startTick >= allocations[*latest].startTick) {
            latest = index;
        }
        if (tick < voice.startTick + voice.durationTicks &&
            (!covering.has_value() ||
             voice.startTick >= allocations[*covering].startTick)) {
            covering = index;
        }
    }
    return covering.has_value() ? covering : latest;
}

SpcCompilationResult SpcCompiler::compile(
    const AllocatedScore& input,
    const SpcMetadata& metadata
) const {
    const bool trackerSong =
        input.song.source_format != ir::SourceFormat::Midi;
    std::optional<AllocatedScore> placeholderCopy;
    if (trackerSong && config_.useUniversalPlaceholderBrr) {
        placeholderCopy = placeholderEmbeddedScore(input);
    }
    const AllocatedScore& score =
        placeholderCopy ? *placeholderCopy : input;
    if (score.allocations.empty()) {
        SpcCompilationResult empty;
        empty.blockers.push_back(
            "The enabled tracks contain no allocatable notes"
        );
        return empty;
    }

    for (const AllocatedVoice& voice : score.allocations) {
        const std::optional<EmbeddedPath> embedded =
            parseEmbeddedPath(voice.bundledSamplePath);
        if (embedded.has_value() &&
            (embedded->sample < 0 ||
             embedded->sample >=
                 static_cast<int>(score.song.embedded_samples.size()))) {
            SpcCompilationResult invalid;
            invalid.blockers.push_back(
                "Embedded sample is missing from the song: " +
                voice.bundledSamplePath
            );
            return invalid;
        }
    }

    std::vector<SampleEntry> samples;
    // in parallel: the sample index, its native group, the stored rate and
    // the voice priority.
    struct PendingNativeBuild {
        std::size_t sampleIndex = 0;
        std::size_t group = 0;
        int rate = 0;
        int priority = 0;
    };
    std::vector<PendingNativeBuild> pendingNative;
    std::vector<SampleIdentity> identities;
    std::vector<std::string> sampleWarnings;
    // Each distinct fallback is reported once, however many notes use it.
    std::set<std::string> reportedWarnings;
    const auto warnOnce = [&](const std::string& message) {
        if (reportedWarnings.insert(message).second) {
            sampleWarnings.push_back(message);
        }
    };
    const SoundFontConversionHooks* hooks =
        config_.soundFontConversionHooks;
    const bool deferred = config_.deferSampleEncoding;
    const auto cancelled = [&]() {
        return hooks != nullptr && hooks->cancel != nullptr &&
               hooks->cancel->load();
    };
    const int peakPolyphony =
        allocatedPeakPolyphony(
            score.allocations
        );
    const std::shared_ptr<const SoundFontBank>
        soundFont =
            config_.useSoundFontForSpc
                ? cachedSoundFont(
                      config_.soundFontPath
                  )
                : nullptr;
    // SoundFont voices play the bank's native sample data. Each distinct span
    // (with its fine tuning) becomes one BRR sample, however many keys use it.
    std::vector<NativeSampleGroup> nativeGroups;
    std::vector<int> voiceNativeGroup(
        score.allocations.size(),
        -1
    );
    std::vector<int> voiceEncodedPitch(
        score.allocations.size(),
        -1
    );
    // The cents an assigned SoundFont sample is shifted by, per voice.
    std::vector<int> voiceShiftCents(
        score.allocations.size(),
        0
    );
    // The playback ratio the SF2 zone model asks for, for the pitch audit.
    std::vector<double> voiceIntendedRatio(
        score.allocations.size(),
        1.0
    );
    std::vector<double> voiceLevelLeft(score.allocations.size(), 1.0);
    std::vector<double> voiceLevelRight(score.allocations.size(), 1.0);
    if (trackerSong) {
        // A tracker note starts at its channel's pan: left is pan, right is the
        // rest, as the pan controller sets them.
        for (std::size_t allocationIndex = 0;
             allocationIndex < score.allocations.size();
             ++allocationIndex) {
            const int pan = std::clamp(
                score.allocations[allocationIndex].pan,
                0,
                127
            );
            voiceLevelLeft[allocationIndex] = pan / 127.0;
            voiceLevelRight[allocationIndex] = (127 - pan) / 127.0;
        }
    }
    std::vector<int> voiceReleaseGain(score.allocations.size(), 0);
    int noiseClock = 0;
    std::map<int, std::size_t> hardwareNoiseNotesByTrack;
    // Procedural programs with a soft release: the GAIN code for key-off.
    for (std::size_t allocationIndex = 0;
         allocationIndex < score.allocations.size();
         ++allocationIndex) {
        const std::optional<int> gmProgram =
            proceduralProgramFromPath(
                score.allocations[allocationIndex]
                    .bundledSamplePath
            );
        const ProceduralProgram* program =
            gmProgram ? findProceduralProgram(*gmProgram)
                      : nullptr;
        if (program != nullptr && program->releaseGain >= 0) {
            voiceReleaseGain[allocationIndex] =
                program->releaseGain;
        }
    }
    // Tracker notes that fade at key-off: a GAIN decrease at a rate that
    // empties the note in the tracker's fade time.
    for (std::size_t allocationIndex = 0;
         allocationIndex < score.allocations.size();
         ++allocationIndex) {
        const AllocatedVoice& voice = score.allocations[allocationIndex];
        if (voice.releaseGain > 0 || voice.releaseTicks > 0.0) {
            const std::int64_t offTick =
                voice.startTick + voice.durationTicks;
            const double tickMilliseconds =
                ticksToMilliseconds(score.song, offTick + 1) -
                ticksToMilliseconds(score.song, offTick);
            const double fadeTicks = voice.releaseTicks > 0.0
                ? voice.releaseTicks
                : 256.0 / std::max(1, voice.releaseGain);
            voiceReleaseGain[allocationIndex] = trackerReleaseGainCode(
                fadeTicks,
                tickMilliseconds
            );
        }
    }
    if (soundFont && !config_.useUniversalPlaceholderBrr) {
        std::map<
            std::tuple<Sf2SampleSpan, int, int, int>,
            std::size_t
        > groupIndex;
        bool warnedMissingDrumPreset = false;
        for (std::size_t allocationIndex = 0;
             allocationIndex < score.allocations.size();
             ++allocationIndex) {
            const AllocatedVoice& voice =
                score.allocations[allocationIndex];
            if (voice.bakedSampleId >= 0) {
                continue;
            }
            const std::optional<SoundFontSampleAssignment> assigned =
                soundFontAssignment(*soundFont, voice);
            if (!assigned && hasBundledSample(voice)) {
                continue;
            }
            voiceShiftCents[allocationIndex] =
                assigned ? assigned->cents : 0;
            const bool drumPreset =
                voice.isPercussion &&
                soundFont->hasPreset(128, 0);
            if (!assigned && voice.isPercussion && !drumPreset &&
                !warnedMissingDrumPreset) {
                warnedMissingDrumPreset = true;
                sampleWarnings.push_back(
                    "SoundFont has no percussion bank 128 preset 0; "
                    "drum notes use their GM bank and program"
                );
            }
            const std::optional<Sf2NoteRegion> explicitRegion =
                assigned
                    ? soundFont->sampleRegion(
                          assigned->sampleIndex,
                          soundFontPresetForNote(
                              *soundFont,
                              voice.isPercussion,
                              voice.gmBank,
                              voice.gmProgram
                          ),
                          voice.isPercussion,
                          voice.pitch,
                          assigned->cents
                      )
                    : std::nullopt;
            std::vector<Sf2NoteRegion> layers;
            if (!explicitRegion) {
                layers = soundFontNoteLayers(
                    *soundFont,
                    voice.isPercussion,
                    voice.gmBank,
                    voice.gmProgram,
                    voice.pitch,
                    voice.velocity
                );
                if (layers.empty()) {
                    continue;
                }
            }
            // Each layer is its own voice; the allocator numbers them in the
            // same zone order. An assigned sample is a single voice.
            const Sf2NoteRegion region =
                explicitRegion
                    ? *explicitRegion
                    : layers[std::min<std::size_t>(
                          static_cast<std::size_t>(voice.layerIndex),
                          layers.size() - 1
                      )];
            const auto [found, inserted] = groupIndex.try_emplace(
                {
                    region.span,
                    region.fineTuning256,
                    region.adsr1,
                    region.adsr2,
                },
                nativeGroups.size()
            );
            if (inserted) {
                NativeSampleGroup group;
                group.span = region.span;
                group.fineTuning256 = region.fineTuning256;
                group.adsr1 = region.adsr1;
                group.adsr2 = region.adsr2;
                group.sampleIndex =
                    assigned ? assigned->sampleIndex
                             : soundFont->sampleIndexOf(region.span);
                nativeGroups.push_back(std::move(group));
            }
            NativeSampleGroup& group =
                nativeGroups[found->second];
            group.maxPlaybackRatio = std::max(
                group.maxPlaybackRatio,
                region.playbackRatio
            );
            {
                const double noteSeconds =
                    (ticksToMilliseconds(
                         score.song,
                         voice.startTick + voice.durationTicks
                     ) -
                     ticksToMilliseconds(
                         score.song,
                         voice.startTick
                     )) /
                    1'000.0;
                group.neededSourceFrames = std::max(
                    group.neededSourceFrames,
                    (noteSeconds + region.releaseSeconds + 0.05) *
                        region.playbackRatio *
                        static_cast<double>(group.span.sourceRate)
                );
            }
            group.usedByPercussion =
                group.usedByPercussion || voice.isPercussion;
            voiceNativeGroup[allocationIndex] =
                static_cast<int>(found->second);
            voiceEncodedPitch[allocationIndex] =
                region.playedKey;
            voiceIntendedRatio[allocationIndex] =
                region.playbackRatio;
            sf2PanToChannelGains(
                region.pan,
                voiceLevelLeft[allocationIndex],
                voiceLevelRight[allocationIndex]
            );
            voiceReleaseGain[allocationIndex] =
                sf2ReleaseToGainCode(region.releaseSeconds);
        }
        parallelFor(
            nativeGroups.size(),
            config_.enableParallelConversion,
            config_.maxWorkerThreads,
            [&](std::size_t index) {
                NativeSampleGroup& group = nativeGroups[index];
                group.pcm = soundFont->spanPcm(group.span);
            }
        );
        if (config_.useHardwareNoise) {
            // Each group's noise test and level are independent, so they run
            // in parallel. The first noise-like group then sets the one noise
            // clock the driver uses; the S-DSP has a single clock for all
            // noise voices.
            const double noiseRms = sDspNoiseFullScaleRms();
            struct NoiseProbe {
                bool noiseLike = false;
                double rms = 0.0;
            };
            std::vector<NoiseProbe> probes(nativeGroups.size());
            parallelFor(
                nativeGroups.size(),
                config_.enableParallelConversion,
                config_.maxWorkerThreads,
                [&](std::size_t index) {
                    const NativeSampleGroup& group = nativeGroups[index];
                    if (group.pcm.empty()) {
                        return;
                    }
                    const std::vector<std::int16_t> pcm32k =
                        resampleLowpass(
                            group.pcm,
                            group.span.sourceRate,
                            32'000
                        );
                    probes[index].noiseLike = looksLikeNoise(pcm32k);
                    probes[index].rms = centeredRms(pcm32k);
                }
            );
            for (std::size_t index = 0;
                 index < nativeGroups.size();
                 ++index) {
                NativeSampleGroup& group = nativeGroups[index];
                if (!probes[index].noiseLike) {
                    continue;
                }
                if (noiseClock == 0) {
                    noiseClock = chooseNoiseClock(
                        resampleLowpass(
                            group.pcm,
                            group.span.sourceRate,
                            32'000
                        )
                    );
                }
                group.hardwareNoise = true;
                // Full-scale noise is much louder than a typical SoundFont
                // hat, so the voice volume carries the source level. The
                // lower bound keeps the note audible at the smallest volume.
                group.noiseLevel = std::clamp(
                    probes[index].rms / noiseRms,
                    1.0 / 127.0,
                    1.0
                );
            }
            for (std::size_t allocationIndex = 0;
                 allocationIndex < score.allocations.size();
                 ++allocationIndex) {
                const int group = voiceNativeGroup[allocationIndex];
                if (group < 0 ||
                    !nativeGroups[static_cast<std::size_t>(group)]
                        .hardwareNoise) {
                    continue;
                }
                const double level =
                    nativeGroups[static_cast<std::size_t>(group)]
                        .noiseLevel;
                voiceLevelLeft[allocationIndex] *= level;
                voiceLevelRight[allocationIndex] *= level;
                ++hardwareNoiseNotesByTrack[
                    score.allocations[allocationIndex].trackIndex
                ];
            }
        }
    }
    // A one-shot sample plays only until its note ends, so the frames past
    // the longest note and its release are never heard. Cropping them shrinks
    // the BRR pool without changing any sound. Loops keep their full span, and
    // hardware noise was classified on the full sample above. With smart trim
    // on, a one-shot is trimmed first and the note's crop then applies to the
    // trimmed sample.
    for (NativeSampleGroup& group : nativeGroups) {
        const bool oneShot =
            group.span.loopEnd <= group.span.loopStart;
        if (!oneShot || group.hardwareNoise) {
            continue;
        }
        if (config_.smartSampleTrim) {
            group.pcm = smartTrimOneShot(
                group.pcm,
                group.span.sourceRate,
                config_.smartSampleTrimLevel
            );
            group.smartTrimmed = true;
        }
        if (group.neededSourceFrames <= 0.0) {
            continue;
        }
        const std::size_t keep = static_cast<std::size_t>(
            std::ceil(group.neededSourceFrames)
        );
        if (keep < group.pcm.size()) {
            group.pcm.resize(std::max<std::size_t>(keep, 1));
        }
    }

    // One row per track and one per drum note that plays a native sample. The
    // row's preset is the one most of its voices play.
    struct RowBuild {
        SoundFontRowInfo info;
        std::set<std::size_t> groups;
        std::map<std::pair<int, int>, std::size_t> presetVoices;
    };
    std::map<std::pair<bool, int>, RowBuild> rowMap;
    for (std::size_t allocationIndex = 0;
         allocationIndex < score.allocations.size();
         ++allocationIndex) {
        const int group = voiceNativeGroup[allocationIndex];
        if (group < 0) {
            continue;
        }
        const AllocatedVoice& voice =
            score.allocations[allocationIndex];
        const auto [rowIt, rowInserted] = rowMap.try_emplace({
            voice.isPercussion,
            voice.isPercussion ? voice.pitch : voice.trackIndex
        });
        RowBuild& row = rowIt->second;
        if (rowInserted) {
            row.info.plan.drum = voice.isPercussion;
            row.info.plan.midiNote =
                voice.isPercussion ? voice.pitch : -1;
            row.info.plan.trackIndex =
                voice.isPercussion ? -1 : voice.trackIndex;
            row.info.shiftCents = voiceShiftCents[allocationIndex];
        }
        row.groups.insert(static_cast<std::size_t>(group));
        if (const std::optional<Sf2PresetChoice> choice =
                soundFontPresetForNote(
                    *soundFont,
                    voice.isPercussion,
                    voice.gmBank,
                    voice.gmProgram
                )) {
            ++row.presetVoices[{choice->bank, choice->program}];
        }
    }
    std::vector<RowBuild> rowBuilds;
    std::vector<SoundFontRowPlan> rowPlans;
    rowBuilds.reserve(rowMap.size());
    for (auto& [key, row] : rowMap) {
        row.info.plan.sampleGroups.assign(
            row.groups.begin(),
            row.groups.end()
        );
        std::size_t bestVoices = 0;
        std::pair<int, int> bestPreset{};
        for (const auto& [preset, voices] : row.presetVoices) {
            if (voices > bestVoices) {
                bestVoices = voices;
                bestPreset = preset;
            }
        }
        if (bestVoices > 0) {
            row.info.presetName = soundFontPresetLabel(
                *soundFont,
                bestPreset.first,
                bestPreset.second
            );
        }
        rowPlans.push_back(row.info.plan);
        rowBuilds.push_back(std::move(row));
    }
    if (hooks != nullptr && hooks->planned) {
        hooks->planned(rowPlans);
    }

    for (std::size_t allocationIndex = 0;
         allocationIndex < score.allocations.size();
         ++allocationIndex) {
        const AllocatedVoice& voice =
            score.allocations[allocationIndex];
        const bool bundled = hasBundledSample(voice);
        identities.push_back({
            config_.useUniversalPlaceholderBrr
                ? 0
                : (bundled
                    ? 0
                    : (voice.bakedSampleId >= 0
                    ? voice.bakedSampleId
                    : (voice.isPercussion
                        ? voice.pitch
                    : (voice.gmProgram >= 0
                        ? voice.gmProgram
                        : voice.srcn)))),
            config_.useUniversalPlaceholderBrr ||
            bundled
                ? -1
                : voice.gmProgram,
            !config_.useUniversalPlaceholderBrr &&
                voice.bakedSampleId >= 0,
            !config_.useUniversalPlaceholderBrr &&
                voice.isPercussion,
            bundled ? voice.bundledSamplePath : std::string{},
            bundled,
            voice.gmBank,
            soundFont ? voice.pitch : -1
        });
    }

    for (std::size_t allocationIndex = 0;
         allocationIndex < identities.size();
         ++allocationIndex) {
        if (voiceNativeGroup[allocationIndex] >= 0) {
            identities[allocationIndex] = SampleIdentity{};
            identities[allocationIndex].soundFontKey =
                nativeSoundFontKeyBase +
                voiceNativeGroup[allocationIndex];
        }
    }

    const SampleCountReductionResult reduction =
        SampleCountReducer::reduce(
            identities,
            config_
        );
    std::vector<std::size_t> allocationSample;
    allocationSample.reserve(reduction.assignment.size());
    for (const std::size_t assignment :
         reduction.assignment) {
        allocationSample.push_back(assignment);
    }
    // A sample shared by voices with different caps takes the lowest one, so
    // every voice that plays it is at or below its own cap. Zero means none.
    std::vector<int> sampleCap(reduction.samples.size(), 0);
    for (std::size_t allocationIndex = 0;
         allocationIndex < score.allocations.size();
         ++allocationIndex) {
        const int cap = voiceRateCap(
            config_,
            score.allocations[allocationIndex]
        );
        int& shared = sampleCap[allocationSample[allocationIndex]];
        if (cap > 0 && (shared == 0 || cap < shared)) {
            shared = cap;
        }
    }

    samples.reserve(reduction.samples.size());
    // Wave name to the first procedural sample that uses it.
    std::map<std::string, std::size_t> proceduralWaveSamples;
    for (std::size_t index = 0;
         index < reduction.samples.size();
         ++index) {
        const SampleIdentity& identity =
            reduction.samples[index];
        std::size_t representativeAllocation = 0;
        while (representativeAllocation <
                   allocationSample.size() &&
               allocationSample[representativeAllocation] !=
                   index) {
            ++representativeAllocation;
        }
        const AllocatedVoice& voice =
            score.allocations[
                std::min(
                    representativeAllocation,
                    score.allocations.size() - 1
                )
            ];

        if (const std::optional<EmbeddedPath> embedded =
                parseEmbeddedPath(identity.bundledSamplePath);
            embedded.has_value()) {
            SampleEntry entry = embeddedAliasEntry(
                *embedded,
                score.song.embedded_samples[
                    static_cast<std::size_t>(embedded->sample)
                ],
                identity
            );
            entry.srcn = static_cast<int>(samples.size());
            samples.push_back(std::move(entry));
            continue;
        }
        PcmSample pcm;
        if (config_.useUniversalPlaceholderBrr) {
            pcm = SampleBank::universalPlaceholder();
        } else if (const std::optional<int> gmProgram =
                       proceduralProgramFromPath(
                           identity.bundledSamplePath
                       );
                   gmProgram.has_value()) {
            const ProceduralProgram& program =
                *findProceduralProgram(*gmProgram);
            SampleEntry entry;
            entry.key = {
                identity.bakedChord,
                identity.sourceId
            };
            entry.brr = proceduralBrrSample(program);
            entry.pcm.sampleRate = entry.brr.sampleRate;
            entry.pcm.basePitch = entry.brr.basePitch;
            entry.pcm.priority = 100;
            entry.adsr1 = program.adsr1;
            entry.adsr2 = program.adsr2;
            entry.preEncoded = true;
            entry.procedural = true;
            entry.proceduralEcho = program.echo;
            entry.vibratoStep =
                proceduralVibratoStep(program.vibratoHz);
            const auto shared =
                proceduralWaveSamples.find(program.wave);
            if (shared != proceduralWaveSamples.end()) {
                entry.brrShare =
                    static_cast<int>(shared->second);
                entry.srcn = samples[shared->second].srcn;
            } else {
                entry.srcn = static_cast<int>(samples.size());
                proceduralWaveSamples.emplace(
                    program.wave,
                    samples.size()
                );
            }
            samples.push_back(std::move(entry));
            continue;
        } else if (!identity.bundledSamplePath.empty()) {
            const std::optional<midi2spc::BrrSample> bundled =
                sampleBank_->addmusicKSample(
                    identity.bundledSamplePath
                );
            if (bundled.has_value()) {
                SampleEntry entry;
                entry.key = {
                    identity.bakedChord,
                    identity.sourceId
                };
                entry.srcn =
                    static_cast<int>(samples.size());
                entry.fixedPercussionPitch =
                    voice.isPercussion;
                const bool looped = bundledLoops(*bundled);
                const int cap = sampleCap[index];
                const bool trimmed =
                    config_.smartSampleTrim && !looped;
                const bool capped =
                    cap > 0 && cap < bundled->sampleRate;
                if (trimmed || capped) {
                    // Conditioned like a SoundFont sample: the BRR is encoded
                    // from the PCM with the sample's tuning and envelope.
                    PcmSample conditioned = bundledPcm(*bundled);
                    if (trimmed) {
                        conditioned.samples = smartTrimOneShot(
                            conditioned.samples,
                            conditioned.sampleRate,
                            config_.smartSampleTrimLevel
                        );
                    }
                    conditioned = capSampleRate(
                        std::move(conditioned),
                        cap
                    );
                    conditioned.priority = 100;
                    entry.pcm = std::move(conditioned);
                    entry.fineTuning256 = bundled->tuning;
                    entry.subtuning = bundled->subtuning;
                    entry.gain = bundled->gain;
                    entry.adsr1 = bundled->adsr1;
                    entry.adsr2 = bundled->adsr2;
                } else {
                    entry.pcm.sampleRate =
                        bundled->sampleRate;
                    entry.pcm.basePitch =
                        bundled->basePitch;
                    entry.pcm.priority = 100;
                    entry.brr = *bundled;
                    entry.preEncoded = true;
                }
                samples.push_back(std::move(entry));
                continue;
            }
            throw std::runtime_error(
                "Assigned bundled BRR sample not found: " +
                identity.bundledSamplePath
            );
        } else if (identity.soundFontKey >=
                   nativeSoundFontKeyBase) {
            const int groupIndex =
                identity.soundFontKey -
                nativeSoundFontKeyBase;
            const NativeSampleGroup& group =
                nativeGroups[static_cast<std::size_t>(groupIndex)];
            SampleEntry entry;
            entry.key = {
                identity.bakedChord,
                identity.sourceId
            };
            entry.nativeGroup = groupIndex;
            entry.srcn = static_cast<int>(samples.size());
            if (group.hardwareNoise) {
                // The S-DSP noise generator replaces the BRR output, so the
                // sample needs only a valid one-block loop as its data.
                entry.hardwareNoise = true;
                entry.preEncoded = true;
                entry.brr.sampleRate = 32'000;
                entry.brr.basePitch = group.span.rootKey;
                entry.brr.bytes = {
                    0x03, 0, 0, 0, 0, 0, 0, 0, 0,
                };
                entry.brr.adsr1 = group.adsr1;
                entry.brr.adsr2 = group.adsr2;
                entry.adsr1 = group.adsr1;
                entry.adsr2 = group.adsr2;
                samples.push_back(std::move(entry));
                continue;
            }
            const int softCap =
                group.usedByPercussion
                    ? config_.soundFontPercussionSampleRate
                    : config_.soundFontMelodicSampleRate;
            const int cap = sampleCap[index] > 0
                                ? std::min(softCap, sampleCap[index])
                                : softCap;
            const int rate = requiredSampleRate(
                group.span.sourceRate,
                group.maxPlaybackRatio,
                cap
            );
            entry.nativeRate = rate;
            pendingNative.push_back({
                samples.size(),
                static_cast<std::size_t>(groupIndex),
                rate,
                voice.priorityWeight
            });
            entry.fineTuning256 = group.fineTuning256;
            entry.adsr1 = group.adsr1;
            entry.adsr2 = group.adsr2;
            samples.push_back(std::move(entry));
            continue;
        } else if (
            identity.bakedChord &&
            identity.sourceId >= 0 &&
            static_cast<std::size_t>(identity.sourceId) <
                score.recipes.size() &&
            score.recipes[
                static_cast<std::size_t>(identity.sourceId)
            ].bakedPcm
        ) {
            pcm = *score.recipes[
                static_cast<std::size_t>(identity.sourceId)
            ].bakedPcm;
        } else if (identity.bakedChord) {
            if (identity.sourceId < 0 ||
                static_cast<std::size_t>(identity.sourceId) >=
                    score.recipes.size()) {
                pcm = sampleBank_->sourceForPitch(voice.pitch);
            } else {
                const MergedSampleRecipe& recipe =
                    score.recipes[
                        static_cast<std::size_t>(identity.sourceId)
                    ];
                const int recipeBank =
                    recipe.sourcePercussion
                        ? 128
                        : std::max(0, recipe.sourceBank);
                const int recipeProgram =
                    recipe.sourcePercussion
                        ? 0
                        : std::max(0, recipe.sourceProgram);
                if (soundFont &&
                    soundFont->hasPreset(
                        recipeBank,
                        recipeProgram
                    )) {
                    pcm = Sf2SampleExtractor::bakeChord(
                        *soundFont,
                        recipe,
                        100,
                        config_.soundFontMelodicSampleRate
                    );
                } else {
                    if (soundFont) {
                        sampleWarnings.push_back(
                            "SoundFont has no preset for bank " +
                            std::to_string(recipeBank) +
                            " program " +
                            std::to_string(recipeProgram) +
                            "; a merged chord used the synthetic bank"
                        );
                    }
                    pcm = bakeChord(*sampleBank_, recipe);
                }
            }
        } else {
            // A note with no native zone plays its SoundFont preset when the
            // font covers it, and the bundled sample when it does not, so a
            // missing bank or zone never stops the export.
            const std::optional<Sf2PresetChoice> preset =
                soundFont
                    ? soundFontPresetForNote(
                          *soundFont,
                          voice.isPercussion,
                          voice.gmBank,
                          voice.gmProgram
                      )
                    : std::nullopt;
            const bool useFontSample =
                preset &&
                !soundFontNoteLayers(
                    *soundFont,
                    voice.isPercussion,
                    voice.gmBank,
                    voice.gmProgram,
                    voice.pitch,
                    voice.velocity
                ).empty();
            if (soundFont && !preset) {
                warnOnce(
                    "SoundFont has no preset for bank " +
                    std::to_string(voice.gmBank) +
                    " program " +
                    std::to_string(std::max(0, voice.gmProgram)) +
                    " or bank 0 with that program; those notes use "
                    "bundled samples"
                );
            } else if (soundFont && !useFontSample) {
                warnOnce(
                    "SoundFont preset for bank " +
                    std::to_string(preset->bank) +
                    " program " +
                    std::to_string(preset->program) +
                    " has no zone for some notes; those notes use "
                    "bundled samples"
                );
            }
            if (useFontSample) {
                const bool drumSample = preset->bank == 128;
                pcm = Sf2SampleExtractor::extract(
                    *soundFont,
                    preset->bank,
                    preset->program,
                    voice.pitch,
                    voice.velocity,
                    drumSample
                        ? config_.soundFontPercussionSampleRate
                        : config_.soundFontMelodicSampleRate,
                    drumSample
                );
            } else {
                pcm = sampleBank_->sourceForPitch(
                    voice.pitch
                );
            }
            pcm.priority = voice.priorityWeight;
        }

        SampleEntry entry;
        entry.key = {
            identity.bakedChord,
            identity.sourceId
        };
        if (!config_.useUniversalPlaceholderBrr) {
            pcm = capSampleRate(std::move(pcm), sampleCap[index]);
        }
        entry.pcm = std::move(pcm);
        entry.srcn = static_cast<int>(samples.size());
        entry.fixedPercussionPitch = false;
        samples.push_back(std::move(entry));
    }

    attachEmbeddedStores(samples, score.song.embedded_samples);

    // The largest jobs start first so the last workers do not idle on one
    // big sample.
    std::sort(
        pendingNative.begin(),
        pendingNative.end(),
        [&](const PendingNativeBuild& left, const PendingNativeBuild& right) {
            return nativeGroups[left.group].pcm.size() >
                   nativeGroups[right.group].pcm.size();
        }
    );
    parallelFor(
        pendingNative.size(),
        config_.enableParallelConversion,
        config_.maxWorkerThreads,
        [&](std::size_t slot) {
            const PendingNativeBuild& build = pendingNative[slot];
            samples[build.sampleIndex].pcm = buildNativeSample(
                nativeGroups[build.group],
                build.rate,
                build.priority
            );
        }
    );

    std::vector<std::size_t> encodeOrder(samples.size());
    for (std::size_t index = 0; index < encodeOrder.size(); ++index) {
        encodeOrder[index] = index;
    }
    std::sort(
        encodeOrder.begin(),
        encodeOrder.end(),
        [&](std::size_t left, std::size_t right) {
            return samples[left].pcm.samples.size() >
                   samples[right].pcm.samples.size();
        }
    );
    // A SoundFont sample comes from the cache when it has the entry for its
    // kept frames and trim state. Otherwise it is encoded.
    std::optional<SoundFontCache> cache;
    if (soundFont && config_.useSoundFontCache &&
        !config_.soundFontCacheDirectory.empty()) {
        cache.emplace(
            config_.soundFontCacheDirectory,
            soundFontContentKey(config_.soundFontPath)
        );
    }
    std::atomic<std::size_t> cacheHits{0};
    // The trim mode a native group's cache entry is keyed by: the configured
    // level when the group was trimmed, otherwise untrimmed.
    const auto cacheTrimOf = [&](const NativeSampleGroup& group)
        -> std::optional<SmartTrimLevel> {
        return group.smartTrimmed
                   ? std::optional(config_.smartSampleTrimLevel)
                   : std::nullopt;
    };
    // Brings a non-pre-encoded sample to its final BRR: from the cache when
    // it has the entry, otherwise by encoding it (and storing the result when
    // the conversion asks). Returns whether the cache supplied it and the
    // bytes stored, or 0 when none were.
    struct Preparation {
        bool fromCache = false;
        std::size_t stored = 0;
    };
    const auto prepareSample = [&](SampleEntry& sample) -> Preparation {
        if (cache && sample.nativeGroup >= 0) {
            const NativeSampleGroup& group =
                nativeGroups[static_cast<std::size_t>(
                    sample.nativeGroup
                )];
            const std::size_t kept = group.pcm.size();
            if (auto cached = cache->find(
                    group.span,
                    group.fineTuning256,
                    group.adsr1,
                    group.adsr2,
                    sample.nativeRate,
                    kept,
                    cacheTrimOf(group)
                )) {
                sample.brr = std::move(*cached);
                sample.brr.tuning =
                    sample.fineTuning256 & 0xFF;
                sample.brr.subtuning = 0;
                sample.brr.adsr1 = sample.adsr1;
                sample.brr.adsr2 = sample.adsr2;
                sample.brrReady = true;
                ++cacheHits;
                return {true, 0};
            }
            encodeSampleEntry(sample);
            if (config_.soundFontCacheWriteOnMiss) {
                // A failed store leaves the sample encoded and unstored; an
                // exception here would end the process from a worker thread.
                try {
                    cache->store(
                        group.span,
                        group.fineTuning256,
                        group.adsr1,
                        group.adsr2,
                        sample.nativeRate,
                        kept,
                        cacheTrimOf(group),
                        sample.brr
                    );
                } catch (const std::exception&) {
                    return {false, 0};
                }
                return {false, sample.brr.bytes.size()};
            }
            return {false, 0};
        }
        encodeSampleEntry(sample);
        return {false, 0};
    };
    // Reports a SoundFont sample as ready to the conversion progress. Hardware
    // noise stores no BRR, so it counts as ready from the start.
    const auto reportReady = [&](const SampleEntry& sample,
                                 const Preparation& preparation) {
        if (hooks != nullptr && hooks->sampleReady &&
            sample.nativeGroup >= 0) {
            hooks->sampleReady(
                static_cast<std::size_t>(sample.nativeGroup),
                preparation.fromCache,
                preparation.stored
            );
        }
    };
    parallelFor(
        encodeOrder.size(),
        config_.enableParallelConversion,
        config_.maxWorkerThreads,
        [&](std::size_t slot) {
            if (cancelled()) {
                return;
            }
            SampleEntry& sample = samples[encodeOrder[slot]];
            if (deferred) {
                describeSampleEntry(sample);
                return;
            }
            if (sample.hardwareNoise || sample.preEncoded) {
                reportReady(sample, {true, 0});
                return;
            }
            reportReady(sample, prepareSample(sample));
        }
    );
    if (cancelled()) {
        SpcCompilationResult cancelledResult;
        cancelledResult.cancelled = true;
        return cancelledResult;
    }

    std::vector<SequenceEvent> events;
    for (std::size_t allocationIndex = 0;
         allocationIndex < score.allocations.size();
         ++allocationIndex) {
        const AllocatedVoice& voice =
            score.allocations[allocationIndex];
        SequenceEvent noteOn;
        noteOn.tick = voice.startTick;
        noteOn.milliseconds =
            ticksToMilliseconds(score.song, voice.startTick);
        noteOn.noteOn = true;
        noteOn.voice = voice;
        noteOn.sampleIndex =
            allocationSample[allocationIndex];
        noteOn.encodedPitch =
            voiceEncodedPitch[allocationIndex];
        noteOn.levelLeft = voiceLevelLeft[allocationIndex];
        noteOn.levelRight = voiceLevelRight[allocationIndex];
        events.push_back(noteOn);

        SequenceEvent noteOff;
        noteOff.tick =
            voice.startTick + voice.durationTicks;
        noteOff.milliseconds =
            ticksToMilliseconds(score.song, noteOff.tick);
        noteOff.voice = voice;
        noteOff.sampleIndex =
            allocationSample[allocationIndex];
        noteOff.encodedPitch =
            voiceEncodedPitch[allocationIndex];
        noteOff.releaseGain = voiceReleaseGain[allocationIndex];
        events.push_back(noteOff);

        if (voice.pitchSlideSemitones != 0.0 &&
            voice.durationTicks > 1) {
            for (int step = 1; step <= 4; ++step) {
                SequenceEvent slide;
                slide.tick =
                    voice.startTick +
                    voice.durationTicks * step / 4;
                slide.milliseconds =
                    ticksToMilliseconds(score.song, slide.tick);
                slide.slide = true;
                slide.slideSemitones =
                    voice.pitchSlideSemitones *
                    static_cast<double>(step) / 4.0;
                slide.voice = voice;
                slide.sampleIndex =
                    allocationSample[allocationIndex];
                slide.encodedPitch =
                    voiceEncodedPitch[allocationIndex];
                events.push_back(slide);
            }
        }
    }

    std::sort(
        events.begin(),
        events.end(),
        [](const SequenceEvent& left, const SequenceEvent& right) {
            if (left.milliseconds != right.milliseconds) {
                return left.milliseconds < right.milliseconds;
            }
            if (left.noteOn != right.noteOn) {
                return !left.noteOn;
            }
            return left.voice.channel < right.voice.channel;
        }
    );

    // The mix is linear in volume, so one simulated pass gives the gain that
    // puts the highest simulated peak at the target. Without normalization,
    // the older headroom (divide by the peak voice count) is used instead.
    // Analysis skips the pass, which needs the encoded audio; the gain then
    // stays at 1 when normalizing.
    double mixGain = 1.0;
    double mixPeakEstimate = 0.0;
    if (deferred && !config_.normalizeMixPeak) {
        mixGain = 1.0 / std::max(1, peakPolyphony);
    }
    if (!deferred) {
        std::vector<std::vector<std::int16_t>> decoded(samples.size());
        parallelFor(
            samples.size(),
            config_.enableParallelConversion,
            config_.maxWorkerThreads,
            [&](std::size_t index) {
                if (!samples[index].hardwareNoise &&
                    !samples[index].brr.bytes.empty()) {
                    decoded[index] =
                        decodeBrrSamples(samples[index].brr.bytes);
                }
            }
        );
        std::vector<MixVoice> mixVoices;
        mixVoices.reserve(score.allocations.size());
        std::int64_t outputSamples = 0;
        for (std::size_t index = 0;
             index < score.allocations.size();
             ++index) {
            const AllocatedVoice& voice = score.allocations[index];
            const std::size_t sampleIndex = allocationSample[index];
            const SampleEntry& sample = samples[sampleIndex];
            const std::int64_t endTick =
                voice.startTick + voice.durationTicks;
            const double startMilliseconds =
                ticksToMilliseconds(score.song, voice.startTick);
            const double endMilliseconds =
                ticksToMilliseconds(score.song, endTick);
            MixVoice mix;
            mix.noise = sample.hardwareNoise;
            if (!mix.noise) {
                // An alias plays its store's audio, from its own block.
                const std::size_t owner =
                    sample.aliasBase >= 0
                        ? static_cast<std::size_t>(sample.aliasBase)
                        : sampleIndex;
                const SampleEntry& ownerSample = samples[owner];
                const std::vector<std::int16_t>& pcm = decoded[owner];
                mix.pcm = &pcm;
                mix.startFrame =
                    sample.aliasBase >= 0
                        ? static_cast<std::size_t>(sample.aliasBlock) * 16
                        : 0;
                const bool looped =
                    !ownerSample.brr.bytes.empty() &&
                    (ownerSample.brr.bytes[
                         ownerSample.brr.bytes.size() - 9
                     ] &
                     0x02) != 0;
                mix.loop = looped && !pcm.empty();
                mix.loopStart = static_cast<std::size_t>(
                    ownerSample.brr.loopStartBlock * 16
                );
                mix.loopEnd = pcm.size();
                const int pitch =
                    voiceEncodedPitch[index] >= 0
                        ? voiceEncodedPitch[index]
                        : voice.pitch;
                mix.step =
                    brrPitchWord(
                        sample.brr,
                        pitch,
                        0.0,
                        sample.fixedPercussionPitch
                    ) /
                    4096.0;
            }
            mix.adsr1 = sample.brr.adsr1;
            mix.adsr2 = sample.brr.adsr2;
            mix.volumeLeft = static_cast<int>(std::lround(
                voice.velocity * voiceLevelLeft[index]
            ));
            mix.volumeRight = static_cast<int>(std::lround(
                voice.velocity * voiceLevelRight[index]
            ));
            mix.onSample = static_cast<std::int64_t>(
                std::llround(startMilliseconds * 32.0)
            );
            mix.offSample = static_cast<std::int64_t>(
                std::llround(endMilliseconds * 32.0)
            );
            mix.releaseGain = static_cast<std::uint8_t>(
                voiceReleaseGain[index]
            );
            outputSamples = std::max(outputSamples, mix.offSample);
            mixVoices.push_back(mix);
        }
        const double rawPeak = simulateMixPeak(
            mixVoices,
            noiseClock,
            outputSamples + 1
        );
        if (config_.normalizeMixPeak) {
            mixGain = rawPeak > 1e-9
                ? config_.mixPeakTarget / rawPeak
                : 1.0;
        } else {
            mixGain = 1.0 / std::max(1, peakPolyphony);
        }
        mixPeakEstimate = rawPeak * mixGain;
    }
    const auto scaleVolume = [&](double value) {
        return std::clamp(
            static_cast<int>(std::lround(value * mixGain)),
            0,
            127
        );
    };

    std::vector<CompactSequenceEvent> compactEvents;
    compactEvents.reserve(events.size());
    for (const SequenceEvent& event : events) {
        CompactSequenceEvent compact;
        compact.tick = event.tick;
        compact.channel = event.voice.channel;
        compact.op = event.slide
            ? CompactSequenceOp::PitchSlide
            : (event.noteOn
                ? CompactSequenceOp::NoteOn
                : CompactSequenceOp::NoteOff);
        compact.pitch = event.voice.pitch;
        compact.velocity = scaleVolume(event.voice.velocity);
        if (event.noteOn && !event.slide) {
            compact.velocityLeft = static_cast<int>(scaleVolume(
                event.voice.velocity * event.levelLeft
            ));
            compact.velocityRight = static_cast<int>(scaleVolume(
                event.voice.velocity * event.levelRight
            ));
        }
        compact.durationTicks =
            static_cast<int>(
                event.voice.durationTicks
            );
        compact.value =
            event.slide
                ? static_cast<int>(
                    std::lround(
                        event.slideSemitones *
                        256.0
                    )
                )
                : event.releaseGain;
        compact.sampleIndex = event.sampleIndex;
        compact.adsr1 = event.voice.adsr1;
        compact.adsr2 = event.voice.adsr2;
        compact.gain = event.voice.gain;
        compact.isPercussion =
            event.voice.isPercussion;
        if (compact.isPercussion) {
            const auto octave =
                config_.drumOctaveOffsets.find(
                    compact.pitch
                );
            if (octave !=
                config_.drumOctaveOffsets.end()) {
                compact.transpose =
                    octave->second * 12;
            }
        }
        if (event.encodedPitch >= 0) {
            compact.pitch = event.encodedPitch;
        }
        compact.milliseconds = event.milliseconds;
        if (hasBundledSample(event.voice)) {
            const SampleEntry& sample =
                samples[event.sampleIndex];
            compact.adsr1 = sample.brr.adsr1;
            compact.adsr2 = sample.brr.adsr2;
            compact.gain = sample.brr.gain;
        }
        compactEvents.push_back(compact);
    }
    for (const ControllerEvent& controller :
         score.song.controller_events) {
        int sDspChannel = -1;
        const AllocatedVoice* nearest = nullptr;
        std::size_t nearestAllocation = 0;
        if (trackerSong) {
            // Tracker channels keep their own effects, so a controller drives
            // the note that covers its tick, never the neighbouring note.
            if (const auto found = trackerControllerAllocation(
                    score.allocations,
                    controller.track,
                    controller.tick
                )) {
                nearest = &score.allocations[*found];
                nearestAllocation = *found;
            }
        } else
        for (std::size_t allocationIndex = 0;
             allocationIndex <
                 score.allocations.size();
             ++allocationIndex) {
            const AllocatedVoice& voice =
                score.allocations[allocationIndex];
            if (voice.trackIndex != controller.track) {
                continue;
            }
            const int sourceMidiChannel =
                voice.sourceMidiChannel >= 0
                    ? voice.sourceMidiChannel
                    : controller.channel;
            if (sourceMidiChannel !=
                controller.channel) {
                continue;
            }
            if (nearest == nullptr ||
                std::abs(
                    voice.startTick - controller.tick
                ) <
                    std::abs(
                        nearest->startTick -
                        controller.tick
                    )) {
                nearest = &voice;
                nearestAllocation =
                    allocationIndex;
            }
        }
        if (nearest != nullptr) {
            sDspChannel = nearest->channel;
        }
        if (sDspChannel < 0) {
            continue;
        }

        CompactSequenceEvent compact;
        compact.tick = controller.tick;
        compact.milliseconds =
            ticksToMilliseconds(
                score.song,
                controller.tick
            );
        compact.channel = sDspChannel;
        compact.controller = controller.controller;
        compact.value =
            controller.controller == 7 &&
            !controller.pitchBend
                ? scaleVolume(controller.value)
                : controller.value;
        if (controller.controller == kTrackerStereoController &&
            !controller.pitchBend) {
            // Both S-DSP volume registers, from the note's volume and pan.
            const int volume = std::clamp(controller.value / 256, 0, 127);
            const int pan = std::clamp(controller.value % 256, 0, 127);
            compact.velocityLeft = scaleVolume(volume * pan / 127.0);
            compact.velocityRight = scaleVolume(volume * (127 - pan) / 127.0);
        }
        compact.op =
            controller.pitchBend
                ? CompactSequenceOp::PitchSlide
                : CompactSequenceOp::Controller;
        if (controller.pitchBend &&
            nearest != nullptr) {
            compact.pitch = nearest->pitch;
            compact.sampleIndex =
                allocationSample[
                    nearestAllocation
                ];
            if (nearest->isPercussion) {
                const auto octave =
                    config_.drumOctaveOffsets.find(
                        nearest->pitch
                    );
                if (octave !=
                    config_.drumOctaveOffsets.end()) {
                    compact.value +=
                        octave->second * 12 * 256;
                }
            }
        }
        compactEvents.push_back(std::move(compact));
    }
    std::sort(
        compactEvents.begin(),
        compactEvents.end(),
        [](const CompactSequenceEvent& left,
           const CompactSequenceEvent& right) {
            if (left.tick != right.tick) {
                return left.tick < right.tick;
            }
            return compactSequencePriority(left.op) <
                   compactSequencePriority(right.op);
        }
    );

    // Lossless first: exact timing, and only bars that match exactly are
    // folded into subroutines. Quantization and controller thinning run only
    // when the lossless sequence cannot fit the 64 KB ARAM budget.
    std::vector<EncoderSample> encoderSamples;
    encoderSamples.reserve(samples.size());
    std::size_t sampleBytes = 0;
    // The song's own echo, and the echo a procedural program needs. A song
    // without echo gets a short buffer when one of its programs asks for it;
    // its other voices keep the dry default.
    const bool songEcho = score.echoParameters.edl > 0;
    HardwareEchoParameters echo = score.echoParameters;
    const bool proceduralEcho = std::any_of(
        samples.begin(),
        samples.end(),
        [](const SampleEntry& sample) {
            return sample.procedural && sample.proceduralEcho;
        }
    );
    if (proceduralEcho && echo.edl == 0) {
        echo.edl = 1;
        echo.efb = 0x40;
        echo.evolLeft = 0x30;
        echo.evolRight = 0x30;
        echo.fir = {0x7F, 0, 0, 0, 0, 0, 0, 0};
    }
    // Tracker songs keep the echo per sample: SetSample loads each voice's
    // echo send from its sample, and a sample is echoed when one of its notes
    // sends through the echo.
    if (trackerSong) {
        for (std::size_t allocationIndex = 0;
             allocationIndex < score.allocations.size();
             ++allocationIndex) {
            if (score.allocations[allocationIndex].echoSend) {
                samples[allocationSample[allocationIndex]].echoSend = true;
            }
        }
    }
    for (const SampleEntry& sample : samples) {
        EncoderSample encoded;
        encoded.srcn = sample.srcn;
        encoded.adsr1 = sample.brr.adsr1;
        encoded.adsr2 = sample.brr.adsr2;
        encoded.gain = sample.brr.gain;
        encoded.echo =
            sample.procedural
                ? sample.proceduralEcho
                : (trackerSong ? sample.echoSend : songEcho);
        encoded.vibratoStep = sample.vibratoStep;
        encoded.pitchSource = sample.brr;
        encoded.pitchSource.bytes.clear();
        encoded.fixedPercussionPitch =
            sample.fixedPercussionPitch;
        encoded.hardwareNoise = sample.hardwareNoise;
        encoderSamples.push_back(std::move(encoded));
        sampleBytes += brrBytesOf(sample);
    }
    SpcDriverParameters driverParameters;
    // The driver follows the populated sample directory (4 bytes per sample,
    // 16-byte aligned), so no ARAM is reserved for unused directory entries.
    // Both stay above page 1, where the SPC700 hardware stack lives.
    const auto driverAddress =
        static_cast<std::uint16_t>(
            (directoryAddress + samples.size() * 4 + 15) & ~15U
        );
    driverParameters.driverAddress = driverAddress;
    driverParameters.directoryAddress = directoryAddress;
    driverParameters.echo = echo;
    driverParameters.noiseClock =
        static_cast<std::uint8_t>(noiseClock);
    driverParameters.echoDefault =
        trackerSong ? 0 : (songEcho ? 0xFF : 0);
    // Tracker songs may use one stream per voice, which the encoder keeps when
    // it is smaller.
    driverParameters.perVoice = trackerSong && config_.perVoiceSequences;
    if (trackerSong && score.song.loop_start_tick >= 0 &&
        score.song.loop_start_tick < score.song.duration_ticks) {
        driverParameters.loop.enabled = true;
        driverParameters.loop.startMilliseconds =
            ticksToMilliseconds(score.song, score.song.loop_start_tick);
        driverParameters.loop.durationMilliseconds =
            ticksToMilliseconds(score.song, score.song.duration_ticks);
    }
    // Procedural samples with vibrato or a per-voice echo send need the
    // extended table and its driver code. Other songs keep the plain driver.
    const bool anyVibrato = std::any_of(
        encoderSamples.begin(),
        encoderSamples.end(),
        [](const EncoderSample& sample) {
            return sample.vibratoStep > 0;
        }
    );
    const bool anyEchoOverride = std::any_of(
        encoderSamples.begin(),
        encoderSamples.end(),
        [&](const EncoderSample& sample) {
            return sample.echo != songEcho;
        }
    );
    driverParameters.vibrato = anyVibrato;
    driverParameters.perVoiceEcho = anyEchoOverride;
    driverParameters.extendedSamples = anyVibrato || anyEchoOverride;
    // Directory (4 bytes per sample), plus the extended sample table (8 bytes)
    // when the song uses it.
    const std::size_t fixedBytes =
        sampleBytes +
        samples.size() *
            (driverParameters.extendedSamples ? 12 : 4) +
        static_cast<std::size_t>(
            std::clamp(echo.edl, 0, 15)
        ) * 2'048;

    struct SequenceAttempt {
        SequenceCompactionResult compaction;
        SpcDriverImage image;
    };
    const auto encodeWith =
        [&](const OptimizerConfig& sequenceConfig) {
            SequenceAttempt attempt;
            attempt.compaction =
                SequenceCompactor(sequenceConfig).compact(
                    score.song,
                    compactEvents
                );
            attempt.image = encodeSpcDriver(
                attempt.compaction,
                encoderSamples,
                driverParameters
            );
            return attempt;
        };
    OptimizerConfig losslessConfig = config_;
    losslessConfig.forceLossySequenceCompression = false;
    SequenceAttempt chosen = encodeWith(losslessConfig);
    bool lossyApplied = false;
    const std::size_t losslessTotal =
        fixedBytes + chosen.image.bytes.size();
    if (config_.enableSequenceCompression &&
        losslessTotal > AramBudget::capacity) {
        // Tracker songs retry with wider controller deadbands (1x, 2x, 4x)
        // while the image still overflows. MIDI gets a single lossy pass. The
        // smallest attempt wins.
        const int passes = trackerSong ? 3 : 1;
        int scale = 1;
        for (int pass = 0; pass < passes; ++pass) {
            OptimizerConfig lossyConfig = config_;
            lossyConfig.forceLossySequenceCompression = true;
            lossyConfig.trackerThinningScale = scale;
            SequenceAttempt lossy = encodeWith(lossyConfig);
            if (fixedBytes + lossy.image.bytes.size() <
                fixedBytes + chosen.image.bytes.size()) {
                chosen = std::move(lossy);
                lossyApplied = true;
            }
            if (fixedBytes + chosen.image.bytes.size() <=
                AramBudget::capacity) {
                break;
            }
            scale *= 2;
        }
    }
    const SequenceCompactionResult& compaction =
        chosen.compaction;
    std::vector<std::uint8_t> driver =
        std::move(chosen.image.bytes);
    const std::size_t driverSetupBytes =
        chosen.image.codeBytes;
    const std::size_t compressedSequenceBytes =
        chosen.image.sequenceBytes;
    // Raw size: the estimate of the unfolded events plus the End opcode.
    const std::size_t rawSequenceBytes =
        compaction.rawBytes + 1;
    const std::size_t emittedNoteOns =
        chosen.image.emittedNoteOnCount;
    const std::map<int, std::size_t> emittedPitchCounts =
        chosen.image.emittedPitchCounts;
    const bool effectiveSequenceCompression =
        config_.enableSequenceCompression;


    SpcCompilationResult result;
    result.warnings = reduction.reasons;
    // One line per distinct message, in the order each first appeared.
    std::set<std::string> seenWarnings(
        result.warnings.begin(),
        result.warnings.end()
    );
    for (const std::string& warning : sampleWarnings) {
        if (seenWarnings.insert(warning).second) {
            result.warnings.push_back(warning);
        }
    }
    if (config_.normalizeMixPeak) {
        if (!deferred) {
            result.warnings.push_back(
                "Normalized the mix: gain " +
                std::to_string(mixGain) +
                ", simulated peak " +
                std::to_string(mixPeakEstimate)
            );
        }
    } else if (peakPolyphony > 1) {
        result.warnings.push_back(
            "Applied S-DSP mix headroom for " +
            std::to_string(peakPolyphony) +
            " simultaneous voices to prevent exported-SPC clipping"
        );
    }
    result.mixGain = mixGain;
    result.mixPeakEstimate = mixPeakEstimate;
    result.noiseClock = noiseClock;
    result.soundFontCacheHits = cacheHits.load();
    result.hardwareNoiseNotesByTrack = hardwareNoiseNotesByTrack;
    for (const SampleEntry& sample : samples) {
        if (sample.hardwareNoise) {
            ++result.hardwareNoiseSampleCount;
        }
    }
    if (lossyApplied) {
        result.sequenceThinned = true;
        result.warnings.push_back(
            "Lossless sequence did not fit ARAM; applied "
            "quantization and controller thinning"
        );
    }
    result.rawSequenceBytes =
        rawSequenceBytes;
    result.sequenceBytes =
        compressedSequenceBytes;
    result.sequenceSubroutines =
        effectiveSequenceCompression
            ? (chosen.image.perVoice
                   ? chosen.image.subroutineCount
                   : compaction.subroutineCount)
            : 0;
    result.perVoiceSequence = chosen.image.perVoice;
    result.sequenceLoops =
        effectiveSequenceCompression
            ? compaction.loopCount
            : 0;
    result.inputNoteCount =
        score.allocations.size();
    result.emittedNoteOnCount =
        emittedNoteOns;
    result.emittedPitchCounts =
        emittedPitchCounts;
    if (result.rawSequenceBytes >
        result.sequenceBytes) {
        result.warnings.push_back(
            "Sequence compression: " +
            std::to_string(
                result.rawSequenceBytes
            ) +
            " -> " +
            std::to_string(
                result.sequenceBytes
            ) + " bytes"
        );
    }
    result.exceedsMaxSampleCount = samples.size() > 256;

    std::uint32_t nextSampleAddress =
        static_cast<std::uint32_t>(
            (driverAddress + driver.size() + 15) & ~15U
        );
    const std::size_t echoBytes =
        static_cast<std::size_t>(
            std::clamp(echo.edl, 0, 15)
        ) * 2'048;
    const std::uint32_t echoStart =
        static_cast<std::uint32_t>(65'536 - echoBytes);

    std::size_t brrBytes = 0;
    for (const SampleEntry& sample : samples) {
        brrBytes += brrBytesOf(sample);
    }
    if (config_.useUniversalPlaceholderBrr) {
        result.warnings.push_back(
            "Universal placeholder BRR active: " +
            std::to_string(brrBytes) +
            " sample-pool bytes shared by all notes"
        );
    }

    AramBudget budget = score.aramBudget;
    // Zero page and the SPC700 stack ($0000-$01FF) cannot hold data, and the
    // driver starts after the directory with 16-byte alignment. That reserved
    // span is charged to the driver segment so the budget matches the layout.
    budget.driver_code = driverSetupBytes +
        (static_cast<std::size_t>(driverAddress) -
         samples.size() * 4);
    budget.sequence_bytecode =
        compressedSequenceBytes;
    budget.sample_directory = samples.size() * 4;
    budget.brr_sample_pool = brrBytes;
    budget.echo_buffer = echoBytes;
    budget.sample_count = samples.size();
    result.sampleCount = samples.size();
    result.driverBytes = driverSetupBytes;
    result.sequenceBytes =
        compressedSequenceBytes;
    result.aramBudget = budget;

    // Per-sample summaries come from the final samples.
    // Each SoundFont voice's playback is the pitch word the sequence writes,
    // compared with the ratio its zone asks for, with the drum octave applied
    // to both sides.
    std::vector<std::size_t> pitchVoices(samples.size(), 0);
    std::vector<std::size_t> pitchDrumVoices(samples.size(), 0);
    std::vector<double> centsAbsSum(samples.size(), 0.0);
    std::vector<double> centsAbsMax(samples.size(), 0.0);
    for (std::size_t allocationIndex = 0;
         allocationIndex < score.allocations.size();
         ++allocationIndex) {
        if (voiceNativeGroup[allocationIndex] < 0) {
            continue;
        }
        const AllocatedVoice& voice =
            score.allocations[allocationIndex];
        const std::size_t sampleIndex =
            allocationSample[allocationIndex];
        const BrrSample& brr = samples[sampleIndex].brr;
        if (brr.sampleRate <= 0) {
            continue;
        }
        const int semitones =
            drumOctaveSemitones(config_.drumOctaveOffsets, voice);
        const double encodedRatio =
            brrPitchWord(
                brr,
                voiceEncodedPitch[allocationIndex],
                semitones
            ) /
            4'096.0 * 32'000.0 / brr.sampleRate;
        const double intendedRatio =
            voiceIntendedRatio[allocationIndex] *
            std::pow(2.0, semitones / 12.0);
        const double cents = std::abs(
            1'200.0 * std::log2(encodedRatio / intendedRatio)
        );
        ++pitchVoices[sampleIndex];
        pitchDrumVoices[sampleIndex] += voice.isPercussion ? 1 : 0;
        centsAbsSum[sampleIndex] += cents;
        centsAbsMax[sampleIndex] =
            std::max(centsAbsMax[sampleIndex], cents);
    }
    result.sampleSummaries.clear();
    for (std::size_t index = 0; index < samples.size(); ++index) {
        const SampleEntry& sample = samples[index];
        SpcSampleSummary summary;
        summary.index = index;
        summary.sampleRate = sample.brr.sampleRate;
        summary.basePitch = sample.brr.basePitch;
        summary.fineTuning256 =
            sample.brr.tuning >= 128 ? sample.brr.tuning - 256
                                     : sample.brr.tuning;
        summary.looped = sample.pcm.loop;
        summary.pcmFrames = sample.pcm.samples.size();
        summary.brrBytes = brrBytesOf(sample);
        summary.soundFontNative = sample.nativeGroup >= 0;
        summary.soundFontVoices = pitchVoices[index];
        summary.soundFontDrumVoices = pitchDrumVoices[index];
        if (pitchVoices[index] > 0) {
            summary.meanAbsCentsError =
                centsAbsSum[index] /
                static_cast<double>(pitchVoices[index]);
            summary.maxAbsCentsError = centsAbsMax[index];
        }
        result.sampleSummaries.push_back(summary);
    }

    // Per-row SoundFont information, from the final samples. A row's primary
    // sample is its longest, which the waveform and loop describe.
    constexpr std::size_t noSample =
        std::numeric_limits<std::size_t>::max();
    std::vector<std::size_t> groupEntry(nativeGroups.size(), noSample);
    for (std::size_t index = 0; index < samples.size(); ++index) {
        const int group = samples[index].nativeGroup;
        if (group >= 0 &&
            groupEntry[static_cast<std::size_t>(group)] == noSample) {
            groupEntry[static_cast<std::size_t>(group)] = index;
        }
    }
    for (RowBuild& build : rowBuilds) {
        SoundFontRowInfo row = std::move(build.info);
        // A row is cached when each sample it encodes has its exact cache
        // entry. Hardware noise stores no BRR, so a noise-only row has none.
        bool allCached = true;
        bool encodesSample = false;
        std::size_t primaryGroup = noSample;
        std::size_t primaryFrames = 0;
        for (const std::size_t groupIndex : row.plan.sampleGroups) {
            if (groupEntry[groupIndex] == noSample) {
                allCached = false;
                continue;
            }
            const NativeSampleGroup& group = nativeGroups[groupIndex];
            const SampleEntry& entry = samples[groupEntry[groupIndex]];
            row.sampleBytes += brrBytesOf(entry);
            if (!group.hardwareNoise) {
                encodesSample = true;
                allCached = allCached &&
                    (entry.brrReady ||
                     (cache &&
                      cache->contains(
                          group.span,
                          group.fineTuning256,
                          group.adsr1,
                          group.adsr2,
                          entry.nativeRate,
                          group.pcm.size(),
                          cacheTrimOf(group)
                      )));
            }
            const std::size_t frames = group.hardwareNoise
                ? group.pcm.size()
                : entry.pcm.samples.size();
            if (primaryGroup == noSample || frames > primaryFrames) {
                primaryGroup = groupIndex;
                primaryFrames = frames;
            }
        }
        row.cached = encodesSample && allCached;
        if (primaryGroup != noSample) {
            const NativeSampleGroup& group = nativeGroups[primaryGroup];
            const SampleEntry& entry = samples[groupEntry[primaryGroup]];
            row.rootNote = group.span.rootKey;
            row.sampleIndex = group.sampleIndex;
            if (group.sampleIndex >= 0) {
                row.sampleName =
                    soundFont->sampleHeaders()[
                        static_cast<std::size_t>(group.sampleIndex)
                    ].name;
            }
            if (group.hardwareNoise) {
                // Noise stores no PCM, so its rate and loop come from the
                // source span.
                row.sampleRate = group.span.sourceRate;
                row.loops = group.span.loopEnd > group.span.loopStart;
                if (row.loops) {
                    row.loopStart = static_cast<int>(
                        group.span.loopStart - group.span.start
                    );
                    row.loopEnd = static_cast<int>(
                        group.span.loopEnd - group.span.start
                    );
                }
                row.waveform = peakWaveform(group.pcm);
            } else {
                row.sampleRate = entry.pcm.sampleRate;
                row.loops = entry.pcm.loop &&
                            !entry.pcm.samples.empty();
                if (row.loops) {
                    row.loopStart = entry.pcm.loopStartSample;
                    row.loopEnd = static_cast<int>(
                        entry.pcm.samples.size()
                    );
                }
                row.waveform = peakWaveform(entry.pcm.samples);
            }
        }
        result.soundFontRows.push_back(std::move(row));
    }

    result.exceedsAramBudget =
        budget.used() > AramBudget::capacity;
    result.aramBudget = budget;
    if (result.exceedsAramBudget ||
        result.exceedsMaxSampleCount) {
        if (result.exceedsAramBudget) {
            result.blockers.push_back(
                "ARAM requirement exceeds 65,536 bytes by " +
                std::to_string(budget.overflow()) +
                " bytes (sequence " +
                std::to_string(budget.sequence_bytecode) +
                ", BRR " +
                std::to_string(budget.brr_sample_pool) +
                ", echo " +
                std::to_string(budget.echo_buffer) +
                "). Universal BRR only reduces the BRR pool."
            );
        }
        if (result.exceedsMaxSampleCount) {
            result.blockers.push_back(
                "Required sample count exceeds the 256 SRCN limit: " +
                std::to_string(samples.size())
            );
        }
        return result;
    }

    nextSampleAddress =
        static_cast<std::uint32_t>(
            (driverAddress + driver.size() + 15) & ~15U
        );
    for (SampleEntry& sample : samples) {
        if (sample.aliasBase >= 0) {
            // An alias sits inside its store's BRR: no bytes of its own.
            continue;
        }
        if (sample.brrShare >= 0) {
            // Same BRR as an earlier procedural sample: same address.
            sample.address =
                samples[static_cast<std::size_t>(sample.brrShare)]
                    .address;
            continue;
        }
        const std::size_t bytes = brrBytesOf(sample);
        if (nextSampleAddress + bytes > echoStart) {
            result.exceedsAramBudget = true;
            result.blockers.push_back(
                "BRR samples overlap the S-DSP echo buffer"
            );
            return result;
        }
        sample.address =
            static_cast<std::uint16_t>(nextSampleAddress);
        nextSampleAddress +=
            static_cast<std::uint32_t>(bytes);
    }

    for (SampleEntry& sample : samples) {
        if (sample.aliasBase < 0) {
            continue;
        }
        const SampleEntry& store =
            samples[static_cast<std::size_t>(sample.aliasBase)];
        sample.address = static_cast<std::uint16_t>(
            store.address + sample.aliasBlock * 9
        );
        sample.brr.loopStartBlock = store.brr.loopStartBlock;
        sample.brr.adsr1 = store.brr.adsr1;
        sample.brr.adsr2 = store.brr.adsr2;
        sample.brr.gain = store.brr.gain;
    }

    if (deferred) {
        // Every size is final, which is all analysis needs; the SPC image
        // is built when an export or preview asks for it.
        result.validSpcImage = true;
        return result;
    }

    std::vector<std::uint8_t> spc(spcFileSize, 0);
    const std::string signature =
        "SNES-SPC700 Sound File Data v0.30";
    std::copy(
        signature.begin(),
        signature.end(),
        spc.begin()
    );
    spc[0x21] = 0x1A;
    spc[0x22] = 0x1A;
    spc[0x23] = 0x26;
    spc[0x24] = 30;
    spc[0x25] =
        static_cast<std::uint8_t>(driverAddress & 0xFF);
    spc[0x26] =
        static_cast<std::uint8_t>(driverAddress >> 8);
    spc[0x27] = 0x00;
    spc[0x28] = 0x00;
    spc[0x29] = 0x00;
    spc[0x2A] = 0x00;
    spc[0x2B] = 0xFF;
    copyTag(spc, 0x2E, 32, metadata.title);
    copyTag(spc, 0x4E, 32, metadata.game);
    copyTag(spc, 0x6E, 16, metadata.dumper);
    copyTag(spc, 0x7E, 32, metadata.comment);
    copyTag(spc, 0x9E, 11, "2026-11-30");
    copyTag(spc, 0xA9, 3, "000");
    copyTag(spc, 0xAC, 5, "0");
    copyTag(spc, 0xB1, 32, metadata.artist);
    spc[0xD1] = 0;
    spc[0xD2] = 2;

    auto* ram =
        spc.data() + 0x100;
    std::copy(
        driver.begin(),
        driver.end(),
        ram + driverAddress
    );

    for (const SampleEntry& sample : samples) {
        const std::size_t entryOffset =
            directoryAddress +
            static_cast<std::size_t>(sample.srcn) * 4;
        const SampleEntry& loopOwner =
            sample.aliasBase >= 0
                ? samples[static_cast<std::size_t>(sample.aliasBase)]
                : sample;
        const std::uint16_t loop =
            static_cast<std::uint16_t>(
                loopOwner.address +
                static_cast<std::uint16_t>(
                    loopOwner.brr.loopStartBlock * 9
                )
            );
        ram[entryOffset] =
            static_cast<std::uint8_t>(sample.address & 0xFF);
        ram[entryOffset + 1] =
            static_cast<std::uint8_t>(sample.address >> 8);
        ram[entryOffset + 2] =
            static_cast<std::uint8_t>(loop & 0xFF);
        ram[entryOffset + 3] =
            static_cast<std::uint8_t>(loop >> 8);
        std::copy(
            sample.brr.bytes.begin(),
            sample.brr.bytes.end(),
            ram + sample.address
        );
    }

    auto* dsp = spc.data() + 0x10100;
    std::fill(dsp, dsp + 0x80, 0);
    dsp[0x0C] = 0x7F;
    dsp[0x1C] = 0x7F;
    dsp[0x6C] = static_cast<std::uint8_t>(noiseClock);
    dsp[0x2C] =
        static_cast<std::uint8_t>(echo.evolLeft);
    dsp[0x3C] =
        static_cast<std::uint8_t>(echo.evolRight);
    dsp[0x0D] =
        static_cast<std::uint8_t>(echo.efb);
    dsp[0x5D] =
        static_cast<std::uint8_t>(directoryAddress >> 8);
    dsp[0x6D] = static_cast<std::uint8_t>(echoStart >> 8);
    dsp[0x7D] =
        static_cast<std::uint8_t>(echo.edl);
    dsp[0x4D] = driverParameters.echoDefault;
    for (int index = 0; index < 8; ++index) {
        dsp[0x0F + index * 0x10] =
            static_cast<std::uint8_t>(
                echo.fir[index]
            );
    }

    result.data = std::move(spc);
    result.validSpcImage = true;
    result.aramBudget = budget;
    result.sampleCount = samples.size();
    result.driverBytes = driverSetupBytes;
    result.sequenceBytes = compressedSequenceBytes;
    return result;
}

} // namespace midi2spc
