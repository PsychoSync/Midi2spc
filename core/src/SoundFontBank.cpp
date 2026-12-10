// stb_vorbis supplies the Ogg Vorbis decoder for SF3 (compressed) samples.
// tsf only compiles SF3 decoding when this header is visible first.
#include "../third_party/stb_vorbis.c"
#define TSF_IMPLEMENTATION
#include "../third_party/tsf.h"

#include "midi2spc/SoundFontBank.h"

#include "midi2spc/SampleConditioning.h"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <istream>
#include <limits>
#include <map>
#include <mutex>
#include <numbers>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

namespace midi2spc {
namespace {

// tsf copies share a reference count with the original font, so every
// tsf_close must be serialized with the mutex that guards tsf_copy.
struct LoadedContext {
    tsf* value = nullptr;
    std::mutex* closeMutex = nullptr;

    LoadedContext(tsf* loaded, std::mutex& mutex)
        : value(loaded), closeMutex(&mutex) {}
    LoadedContext(const LoadedContext&) = delete;
    LoadedContext& operator=(const LoadedContext&) = delete;
    ~LoadedContext() {
        if (value != nullptr) {
            std::lock_guard lock(*closeMutex);
            tsf_close(value);
        }
    }
};

std::uint64_t stablePathHash(const std::filesystem::path& path) {
    const std::string absolute =
        std::filesystem::absolute(path).lexically_normal().string();
    return static_cast<std::uint64_t>(
        std::hash<std::string>{}(absolute)
    );
}

// The sample and preset tables the tsf loader does not expose, read from the
// file's pdta chunk (SF2 section 7).
struct SoundFontTables {
    std::vector<Sf2SampleHeader> headers;
    // Frames in the sample pool (the smpl chunk), which the headers index.
    std::uint32_t poolFrames = 0;
    struct PresetEntry {
        int bank = 0;
        int program = 0;
        std::vector<Sf2PresetSample> samples;
    };
    std::vector<PresetEntry> presets;
};

constexpr std::size_t shdrRecordSize = 46;
constexpr std::size_t phdrRecordSize = 38;
constexpr std::size_t instRecordSize = 22;
constexpr std::size_t bagRecordSize = 4;
constexpr std::size_t genRecordSize = 4;
constexpr std::uint16_t genInstrument = 41;
constexpr std::uint16_t genSampleId = 53;
constexpr std::uint16_t genOverridingRootKey = 58;

std::uint16_t readLe16(const std::uint8_t* data) {
    return static_cast<std::uint16_t>(
        data[0] | (data[1] << 8)
    );
}

std::uint32_t readLe32(const std::uint8_t* data) {
    return static_cast<std::uint32_t>(data[0]) |
           (static_cast<std::uint32_t>(data[1]) << 8) |
           (static_cast<std::uint32_t>(data[2]) << 16) |
           (static_cast<std::uint32_t>(data[3]) << 24);
}

// Reads the 8-byte chunk header at `position`; false when the file ends.
bool readChunkHeader(
    std::istream& in,
    std::uint64_t position,
    std::string& id,
    std::uint32_t& size
) {
    std::array<std::uint8_t, 8> header{};
    in.clear();
    in.seekg(static_cast<std::streamoff>(position));
    in.read(reinterpret_cast<char*>(header.data()), header.size());
    if (!in) {
        return false;
    }
    id.assign(reinterpret_cast<const char*>(header.data()), 4);
    size = readLe32(header.data() + 4);
    return true;
}

std::vector<std::uint8_t> readBytes(
    std::istream& in,
    std::uint64_t position,
    std::uint32_t size
) {
    std::vector<std::uint8_t> bytes(size);
    in.clear();
    in.seekg(static_cast<std::streamoff>(position));
    in.read(reinterpret_cast<char*>(bytes.data()), size);
    if (!in) {
        bytes.clear();
    }
    return bytes;
}

// The span tsf gives a sample's zone: the end is one past the header's
// inclusive end, clamped to the pool, and the loop end is exclusive.
Sf2SampleSpan headerSpan(
    const Sf2SampleHeader& header,
    std::uint32_t poolFrames
) {
    Sf2SampleSpan span;
    span.start = header.start;
    span.end = header.end > 0 && header.end < poolFrames
                   ? header.end + 1
                   : poolFrames;
    span.sourceRate = header.sampleRate;
    span.rootKey = header.originalPitch;
    if (header.loopStart < header.loopEnd &&
        header.loopEnd <= poolFrames) {
        span.loopStart = header.loopStart;
        span.loopEnd = header.loopEnd;
    }
    return span;
}

// Adds the samples an instrument's zones reference. A global zone (the first
// one without a sample) supplies the root key of the zones after it.
void appendInstrumentSamples(
    const std::vector<std::uint8_t>& instruments,
    const std::vector<std::uint8_t>& bags,
    const std::vector<std::uint8_t>& generators,
    std::size_t instrument,
    const std::vector<Sf2SampleHeader>& headers,
    std::vector<Sf2PresetSample>& samples
) {
    const std::size_t instrumentCount =
        instruments.size() / instRecordSize - 1;
    const std::size_t bagCount = bags.size() / bagRecordSize;
    const std::size_t generatorCount =
        generators.size() / genRecordSize;
    if (instruments.size() < 2 * instRecordSize ||
        instrument >= instrumentCount) {
        return;
    }
    const std::uint8_t* record =
        instruments.data() + instrument * instRecordSize;
    const std::size_t firstBag = readLe16(record + 20);
    const std::size_t endBag =
        readLe16(record + instRecordSize + 20);
    int globalRoot = -1;
    for (std::size_t zone = firstBag;
         zone < endBag && zone + 1 < bagCount;
         ++zone) {
        const std::size_t firstGen =
            readLe16(bags.data() + zone * bagRecordSize);
        const std::size_t endGen =
            readLe16(bags.data() + (zone + 1) * bagRecordSize);
        int sampleId = -1;
        int root = -1;
        for (std::size_t gen = firstGen;
             gen < endGen && gen < generatorCount;
             ++gen) {
            const std::uint8_t* entry =
                generators.data() + gen * genRecordSize;
            const std::uint16_t oper = readLe16(entry);
            const int amount = readLe16(entry + 2);
            if (oper == genSampleId) {
                sampleId = amount;
            } else if (oper == genOverridingRootKey &&
                       amount <= 127) {
                root = amount;
            }
        }
        if (sampleId < 0) {
            if (zone == firstBag) {
                globalRoot = root;
            }
            continue;
        }
        if (sampleId >= static_cast<int>(headers.size())) {
            continue;
        }
        if (root < 0) {
            root = globalRoot;
        }
        const bool seen = std::any_of(
            samples.begin(),
            samples.end(),
            [&](const Sf2PresetSample& sample) {
                return sample.sampleIndex == sampleId;
            }
        );
        if (!seen) {
            samples.push_back({
                sampleId,
                root >= 0
                    ? root
                    : headers[static_cast<std::size_t>(sampleId)]
                          .originalPitch
            });
        }
    }
}

SoundFontTables parseSoundFontTables(
    const std::filesystem::path& path
) {
    SoundFontTables tables;
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return tables;
    }
    in.seekg(0, std::ios::end);
    const auto fileSize =
        static_cast<std::uint64_t>(in.tellg());
    std::string id;
    std::uint32_t size = 0;
    if (fileSize < 12 ||
        !readChunkHeader(in, 0, id, size) || id != "RIFF") {
        return tables;
    }
    const std::vector<std::uint8_t> form = readBytes(in, 8, 4);
    if (form.size() != 4 ||
        std::string_view(
            reinterpret_cast<const char*>(form.data()), 4
        ) != "sfbk") {
        return tables;
    }

    std::vector<std::uint8_t> phdr;
    std::vector<std::uint8_t> pbag;
    std::vector<std::uint8_t> pgen;
    std::vector<std::uint8_t> inst;
    std::vector<std::uint8_t> ibag;
    std::vector<std::uint8_t> igen;
    std::vector<std::uint8_t> shdr;
    std::uint64_t position = 12;
    while (position + 8 <= fileSize &&
           readChunkHeader(in, position, id, size)) {
        const std::uint64_t next =
            position + 8 + size + (size & 1U);
        if (id == "LIST" && position + 12 <= fileSize) {
            const std::vector<std::uint8_t> type =
                readBytes(in, position + 8, 4);
            const std::string_view listType(
                reinterpret_cast<const char*>(type.data()),
                type.size()
            );
            if (listType == "sdta" || listType == "pdta") {
                const std::uint64_t listEnd =
                    std::min(fileSize, position + 8 + size);
                std::uint64_t child = position + 12;
                std::string childId;
                std::uint32_t childSize = 0;
                while (child + 8 <= listEnd &&
                       readChunkHeader(in, child, childId, childSize) &&
                       child + 8 + childSize <= listEnd) {
                    if (listType == "sdta" && childId == "smpl") {
                        tables.poolFrames = childSize / 2;
                    } else if (listType == "pdta") {
                        std::vector<std::uint8_t>* target = nullptr;
                        if (childId == "phdr") target = &phdr;
                        if (childId == "pbag") target = &pbag;
                        if (childId == "pgen") target = &pgen;
                        if (childId == "inst") target = &inst;
                        if (childId == "ibag") target = &ibag;
                        if (childId == "igen") target = &igen;
                        if (childId == "shdr") target = &shdr;
                        if (target != nullptr) {
                            *target = readBytes(
                                in,
                                child + 8,
                                childSize
                            );
                        }
                    }
                    child += 8 + childSize + (childSize & 1U);
                }
            }
        }
        position = next;
    }

    const std::size_t shdrCount = shdr.size() / shdrRecordSize;
    for (std::size_t index = 0;
         index + 1 < shdrCount;
         ++index) {
        const std::uint8_t* record =
            shdr.data() + index * shdrRecordSize;
        Sf2SampleHeader header;
        header.index = static_cast<int>(index);
        header.name.assign(
            reinterpret_cast<const char*>(record),
            strnlen(reinterpret_cast<const char*>(record), 20)
        );
        header.start = readLe32(record + 20);
        header.end = readLe32(record + 24);
        header.loopStart = readLe32(record + 28);
        header.loopEnd = readLe32(record + 32);
        header.sampleRate = static_cast<int>(readLe32(record + 36));
        header.originalPitch = record[40];
        header.pitchCorrection =
            static_cast<std::int8_t>(record[41]);
        header.sampleType = readLe16(record + 44);
        if ((header.sampleType & 0x30) != 0) {
            return SoundFontTables{};
        }
        tables.headers.push_back(header);
    }

    const std::size_t presetCount = phdr.size() / phdrRecordSize;
    const std::size_t bagCount = pbag.size() / bagRecordSize;
    const std::size_t generatorCount = pgen.size() / genRecordSize;
    for (std::size_t preset = 0;
         preset + 1 < presetCount;
         ++preset) {
        const std::uint8_t* record =
            phdr.data() + preset * phdrRecordSize;
        SoundFontTables::PresetEntry entry;
        entry.program = readLe16(record + 20);
        entry.bank = readLe16(record + 22);
        const std::size_t firstBag = readLe16(record + 24);
        const std::size_t endBag =
            readLe16(record + phdrRecordSize + 24);
        for (std::size_t zone = firstBag;
             zone < endBag && zone + 1 < bagCount;
             ++zone) {
            const std::size_t firstGen =
                readLe16(pbag.data() + zone * bagRecordSize);
            const std::size_t endGen =
                readLe16(pbag.data() + (zone + 1) * bagRecordSize);
            int instrument = -1;
            for (std::size_t gen = firstGen;
                 gen < endGen && gen < generatorCount;
                 ++gen) {
                const std::uint8_t* generator =
                    pgen.data() + gen * genRecordSize;
                if (readLe16(generator) == genInstrument) {
                    instrument = readLe16(generator + 2);
                }
            }
            if (instrument >= 0) {
                appendInstrumentSamples(
                    inst,
                    ibag,
                    igen,
                    static_cast<std::size_t>(instrument),
                    tables.headers,
                    entry.samples
                );
            }
        }
        tables.presets.push_back(std::move(entry));
    }
    return tables;
}

// Estimates the fundamental (Hz) of a sample pool range from the normalized
// autocorrelation of a window just after its onset. Empty when the signal
// does not repeat clearly enough to be pitched.
std::optional<double> fundamentalFrequency(
    const float* pool,
    std::size_t begin,
    std::size_t end,
    int sampleRate
) {
    constexpr double minimumHz = 10.0;
    constexpr double maximumHz = 4'000.0;
    constexpr double windowSeconds = 0.3;
    constexpr double onsetSeconds = 0.02;
    constexpr double clarity = 0.85;
    if (sampleRate <= 0 || end <= begin) {
        return std::nullopt;
    }
    const double rate = sampleRate;
    float peak = 0.0F;
    std::size_t onset = begin;
    for (std::size_t index = begin; index < end; ++index) {
        peak = std::max(peak, std::abs(pool[index]));
    }
    if (peak <= 1e-4F) {
        return std::nullopt;
    }
    while (onset < end &&
           std::abs(pool[onset]) < 0.1F * peak) {
        ++onset;
    }
    const std::size_t windowStart = std::min(
        end,
        onset + static_cast<std::size_t>(onsetSeconds * rate)
    );
    const std::size_t window = std::min(
        end - windowStart,
        static_cast<std::size_t>(windowSeconds * rate)
    );
    const std::size_t minLag = std::max<std::size_t>(
        2,
        static_cast<std::size_t>(rate / maximumHz)
    );
    const std::size_t maxLag = std::min(
        window / 2,
        static_cast<std::size_t>(rate / minimumHz)
    );
    if (maxLag <= minLag + 2) {
        return std::nullopt;
    }

    const float* signal = pool + windowStart;
    std::vector<double> correlation(maxLag + 2, 0.0);
    double bestCorrelation = 0.0;
    for (std::size_t lag = minLag; lag <= maxLag + 1; ++lag) {
        double product = 0.0;
        double energyHead = 0.0;
        double energyTail = 0.0;
        const std::size_t count = window - lag;
        for (std::size_t index = 0; index < count; ++index) {
            const double head = signal[index];
            const double tail = signal[index + lag];
            product += head * tail;
            energyHead += head * head;
            energyTail += tail * tail;
        }
        const double denominator =
            std::sqrt(energyHead * energyTail);
        correlation[lag] =
            denominator > 0.0 ? product / denominator : 0.0;
        if (lag <= maxLag) {
            bestCorrelation =
                std::max(bestCorrelation, correlation[lag]);
        }
    }
    if (bestCorrelation < clarity) {
        return std::nullopt;
    }
    // The shortest lag that is a local peak near the best one is the
    // fundamental; longer multiples of the period score similarly.
    for (std::size_t lag = minLag + 1; lag <= maxLag; ++lag) {
        const double value = correlation[lag];
        if (value < 0.9 * bestCorrelation ||
            value < correlation[lag - 1] ||
            value < correlation[lag + 1]) {
            continue;
        }
        const double before = correlation[lag - 1];
        const double after = correlation[lag + 1];
        const double curvature = before - 2.0 * value + after;
        const double offset =
            curvature < 0.0
                ? 0.5 * (before - after) / curvature
                : 0.0;
        return rate / (static_cast<double>(lag) + offset);
    }
    return std::nullopt;
}


double ticksToSeconds(
    const SongIR& song,
    std::int64_t tick
) {
    double seconds = 0.0;
    std::int64_t previousTick = 0;
    double bpm = 120.0;
    for (const TempoEvent& event : song.tempo_events) {
        if (event.tick > tick) {
            break;
        }
        if (event.tick > previousTick) {
            seconds +=
                static_cast<double>(event.tick - previousTick) *
                60.0 /
                (bpm *
                 std::max(1, song.ticks_per_quarter_note));
            previousTick = event.tick;
        }
        if (event.bpm > 0.0) {
            bpm = event.bpm;
        }
    }
    if (tick > previousTick) {
        seconds +=
            static_cast<double>(tick - previousTick) *
            60.0 /
            (bpm *
             std::max(1, song.ticks_per_quarter_note));
    }
    return seconds;
}

struct LoopSelection {
    bool loop = false;
    std::size_t start = 0;
    std::size_t end = 0;
};

double rms(
    const std::vector<std::int16_t>& samples,
    std::size_t offset,
    std::size_t count
) {
    if (count == 0 || offset >= samples.size()) {
        return 0.0;
    }
    const std::size_t end =
        std::min(samples.size(), offset + count);
    long double sum = 0.0;
    for (std::size_t index = offset; index < end; ++index) {
        const long double value = samples[index];
        sum += value * value;
    }
    return std::sqrt(
        static_cast<double>(sum / (end - offset))
    );
}

LoopSelection detectLoop(
    const std::vector<std::int16_t>& samples,
    int sampleRate,
    bool percussion
) {
    if (percussion || samples.size() < 2U * 16U) {
        return {};
    }
    const std::size_t searchStart =
        static_cast<std::size_t>(
            std::min<std::size_t>(
                samples.size() / 2,
                static_cast<std::size_t>(
                    sampleRate * 0.18
                )
            )
        );
    const std::size_t desiredWindow =
        static_cast<std::size_t>(sampleRate * 0.075);
    const std::size_t minimumPeriod =
        std::max<std::size_t>(16, sampleRate / 160);
    const std::size_t maximumPeriod =
        std::min<std::size_t>(
            static_cast<std::size_t>(sampleRate * 0.30),
            samples.size() / 2
        );
    if (searchStart + desiredWindow >= samples.size() ||
        maximumPeriod <= minimumPeriod) {
        return {};
    }

    std::size_t bestStart = 0;
    std::size_t bestPeriod = 0;
    double bestError =
        std::numeric_limits<double>::max();
    for (std::size_t period =
             (minimumPeriod + 15) / 16 * 16;
         period <= maximumPeriod;
         period += 16) {
        double error = 0.0;
        const std::size_t compare =
            std::min(
                desiredWindow,
                samples.size() - searchStart - period
            );
        if (compare < 128) {
            continue;
        }
        for (std::size_t index = 0;
             index < compare;
             index += 4) {
            const double difference =
                static_cast<double>(
                    samples[searchStart + index]
                ) -
                static_cast<double>(
                    samples[searchStart + period + index]
                );
            error += std::abs(difference);
        }
        error /= static_cast<double>(compare / 4);
        if (error < bestError) {
            bestError = error;
            bestPeriod = period;
            bestStart = searchStart;
        }
    }
    const double level =
        std::max(1.0, rms(samples, bestStart, desiredWindow));
    if (bestPeriod == 0 ||
        bestError > level * 0.14) {
        return {};
    }
    while (bestStart > 0 &&
           std::abs(samples[bestStart]) >
               static_cast<int>(level * 0.08) &&
           bestStart + 1 < samples.size()) {
        ++bestStart;
    }
    bestStart -= bestStart % 16;
    const std::size_t maximumLength =
        samples.size() - bestStart;
    const std::size_t cycles =
        std::max<std::size_t>(
            1,
            maximumLength / bestPeriod
        );
    const std::size_t loopEnd =
        bestStart + cycles * bestPeriod;
    return {
        true,
        bestStart,
        loopEnd
    };
}

PcmSample normalizeAndTrim(
    std::vector<std::int16_t> rendered,
    int sampleRate,
    int basePitch,
    bool percussion,
    int priority
) {
    std::int32_t peak = 0;
    for (const std::int16_t sample : rendered) {
        peak = std::max<std::int32_t>(
            peak,
            std::abs(static_cast<std::int32_t>(sample))
        );
    }
    if (peak == 0) {
        throw std::runtime_error(
            "The selected SoundFont preset rendered silent PCM"
        );
    }
    const double gain =
        std::min(
            1.35,
            30'000.0 / static_cast<double>(peak)
        );
    for (std::int16_t& sample : rendered) {
        sample = static_cast<std::int16_t>(
            std::clamp(
                std::lround(
                    static_cast<double>(sample) * gain
                ),
                -32'768L,
                32'767L
            )
        );
    }

    LoopSelection loop =
        detectLoop(rendered, sampleRate, percussion);
    if (!loop.loop) {
        const double cutoff =
            32'767.0 * std::pow(10.0, -48.0 / 20.0);
        std::size_t last =
            rendered.empty() ? 0 : rendered.size();
        while (last > 16 &&
               std::abs(
                   static_cast<int>(
                       rendered[last - 1]
                   )
               ) < cutoff) {
            --last;
        }
        last = std::min(
            rendered.size(),
            std::max<std::size_t>(16, last + 64)
        );
        rendered.resize((last + 15) / 16 * 16, 0);
    } else {
        const std::size_t end =
            std::min(
                rendered.size(),
                loop.end
            );
        rendered.resize((end + 15) / 16 * 16, 0);
    }

    PcmSample sample;
    sample.sampleRate = sampleRate;
    sample.basePitch = basePitch;
    sample.loop = loop.loop;
    sample.loopStartSample =
        static_cast<int>(loop.start);
    sample.priority = priority;
    sample.samples = std::move(rendered);
    return sample;
}

struct CacheKey {
    std::uint64_t bankPath = 0;
    int bank = 0;
    int program = 0;
    int key = 0;
    int velocity = 0;
    int sampleRate = 0;
    bool percussion = false;
    int durationMilliseconds = 0;

    bool operator==(const CacheKey&) const = default;
};

struct CacheKeyHash {
    std::size_t operator()(const CacheKey& key) const {
        std::size_t hash =
            std::hash<std::uint64_t>{}(key.bankPath);
        const auto mix = [&](std::size_t value) {
            hash ^= value + 0x9E3779B9 +
                    (hash << 6) + (hash >> 2);
        };
        mix(std::hash<int>{}(key.bank));
        mix(std::hash<int>{}(key.program));
        mix(std::hash<int>{}(key.key));
        mix(std::hash<int>{}(key.velocity));
        mix(std::hash<int>{}(key.sampleRate));
        mix(std::hash<bool>{}(key.percussion));
        mix(std::hash<int>{}(key.durationMilliseconds));
        return hash;
    }
};


std::mutex extractionCacheMutex;
std::unordered_map<CacheKey, PcmSample, CacheKeyHash>
    extractionCache;

} // namespace

std::uint64_t soundFontFileFingerprint(
    const std::filesystem::path& path
) {
    std::error_code error;
    const std::uintmax_t size =
        std::filesystem::file_size(path, error);
    const auto modified =
        std::filesystem::last_write_time(path, error)
            .time_since_epoch()
            .count();
    std::uint64_t hash =
        static_cast<std::uint64_t>(size);
    hash ^= static_cast<std::uint64_t>(modified) +
            0x9E3779B97F4A7C15ULL + (hash << 6) +
            (hash >> 2);
    return hash;
}

class SoundFontBank::Impl {
public:
    Impl(const std::filesystem::path& sourcePath)
        : sourcePath(
              std::filesystem::absolute(sourcePath)
                  .lexically_normal()
          ),
          handle(
              tsf_load_filename(
                  this->sourcePath.string().c_str()
              )
          ) {
        if (handle == nullptr) {
            throw std::runtime_error(
                "Unable to load SoundFont: " +
                sourcePath.string()
            );
        }
        const int count =
            tsf_get_presetcount(handle);
        presets.reserve(
            static_cast<std::size_t>(count)
        );
        for (int index = 0; index < count; ++index) {
            presets.push_back({
                index,
                handle->presets[index].bank,
                handle->presets[index].preset,
                tsf_get_presetname(handle, index)
                    ?: std::string{}
            });
        }
        key = stablePathHash(sourcePath) ^
              (soundFontFileFingerprint(sourcePath) *
               0x9E3779B97F4A7C15ULL);
        tables = parseSoundFontTables(this->sourcePath);
    }

    ~Impl() {
        if (handle != nullptr) {
            tsf_close(handle);
        }
    }

    LoadedContext copy() {
        std::lock_guard lock(copyMutex);
        tsf* copied = tsf_copy(handle);
        if (copied == nullptr) {
            throw std::runtime_error(
                "Unable to copy SoundFont renderer"
            );
        }
        return LoadedContext(copied, copyMutex);
    }

    std::filesystem::path sourcePath;
    tsf* handle = nullptr;
    std::vector<SoundFontPreset> presets;
    std::uint64_t key = 0;
    std::mutex copyMutex;
    SoundFontTables tables;
};

SoundFontBank::SoundFontBank(
    const std::filesystem::path& path
)
    : impl_(std::make_shared<Impl>(path)) {}

SoundFontBank::~SoundFontBank() = default;
SoundFontBank::SoundFontBank(
    SoundFontBank&&
) noexcept = default;
SoundFontBank& SoundFontBank::operator=(
    SoundFontBank&&
) noexcept = default;

bool SoundFontBank::hasPreset(
    int bank,
    int program
) const {
    return impl_ != nullptr &&
           tsf_get_presetindex(
               impl_->handle,
               bank,
               program
           ) >= 0;
}

const std::filesystem::path&
SoundFontBank::path() const noexcept {
    static const std::filesystem::path empty;
    return impl_ == nullptr ? empty : impl_->sourcePath;
}

std::uint64_t SoundFontBank::cacheKey() const noexcept {
    return impl_ == nullptr ? 0 : impl_->key;
}

const std::vector<SoundFontPreset>&
SoundFontBank::presets() const noexcept {
    static const std::vector<SoundFontPreset> empty;
    return impl_ == nullptr ? empty : impl_->presets;
}

const std::vector<Sf2SampleHeader>&
SoundFontBank::sampleHeaders() const noexcept {
    static const std::vector<Sf2SampleHeader> empty;
    return impl_ == nullptr ? empty : impl_->tables.headers;
}

std::vector<Sf2PresetSample> SoundFontBank::presetSamples(
    int bank,
    int program
) const {
    if (impl_ != nullptr) {
        for (const SoundFontTables::PresetEntry& entry :
             impl_->tables.presets) {
            if (entry.bank == bank && entry.program == program) {
                return entry.samples;
            }
        }
    }
    return {};
}

int SoundFontBank::sampleIndexOf(const Sf2SampleSpan& span) const {
    if (impl_ == nullptr) {
        return -1;
    }
    const std::uint32_t pool = impl_->tables.poolFrames;
    const std::vector<Sf2SampleHeader>& headers =
        impl_->tables.headers;
    for (const Sf2SampleHeader& header : headers) {
        const Sf2SampleSpan candidate = headerSpan(header, pool);
        if (candidate.start == span.start &&
            candidate.end == span.end) {
            return header.index;
        }
    }
    // A zone with a generator offset starts inside its sample's range.
    for (const Sf2SampleHeader& header : headers) {
        const Sf2SampleSpan candidate = headerSpan(header, pool);
        if (candidate.start <= span.start &&
            span.start < candidate.end) {
            return header.index;
        }
    }
    return -1;
}

std::optional<double> SoundFontBank::sampleFundamentalHz(
    int sampleIndex
) const {
    if (impl_ == nullptr || impl_->handle == nullptr ||
        sampleIndex < 0 ||
        static_cast<std::size_t>(sampleIndex) >=
            impl_->tables.headers.size()) {
        return std::nullopt;
    }
    const Sf2SampleSpan span = headerSpan(
        impl_->tables.headers[static_cast<std::size_t>(sampleIndex)],
        impl_->tables.poolFrames
    );
    return fundamentalFrequency(
        impl_->handle->fontSamples,
        span.start,
        span.end,
        span.sourceRate
    );
}

std::optional<Sf2NoteRegion> SoundFontBank::sampleRegion(
    int sampleIndex,
    std::optional<Sf2PresetChoice> preset,
    bool percussion,
    int key,
    int shiftCents
) const {
    if (impl_ == nullptr || impl_->handle == nullptr ||
        sampleIndex < 0 ||
        static_cast<std::size_t>(sampleIndex) >=
            impl_->tables.headers.size()) {
        return std::nullopt;
    }
    const Sf2SampleHeader& header =
        impl_->tables.headers[static_cast<std::size_t>(sampleIndex)];
    Sf2NoteRegion result;
    result.span = headerSpan(header, impl_->tables.poolFrames);
    // SF2 defaults: no attack, decay or release, and full sustain.
    const SDspEnvelope defaults = sf2VolumeEnvelopeToSDsp(0.0, 0.0, 1.0);
    result.adsr1 = defaults.adsr1;
    result.adsr2 = defaults.adsr2;

    const int presetIndex =
        preset ? tsf_get_presetindex(
                     impl_->handle,
                     preset->bank,
                     preset->program
                 )
               : -1;
    if (presetIndex >= 0) {
        const tsf_preset& zonePreset =
            impl_->handle->presets[presetIndex];
        for (int index = 0; index < zonePreset.regionNum; ++index) {
            const tsf_region& region = zonePreset.regions[index];
            if (region.offset != result.span.start ||
                region.end != result.span.end) {
                continue;
            }
            const bool looping =
                region.loop_mode != TSF_LOOPMODE_NONE &&
                region.loop_start < region.loop_end;
            result.span.loopStart = looping ? region.loop_start : 0;
            result.span.loopEnd = looping ? region.loop_end + 1 : 0;
            result.span.attenuationCentibels =
                static_cast<int>(std::lround(region.attenuation * 10.0F));
            const SDspEnvelope envelope = sf2VolumeEnvelopeToSDsp(
                region.ampenv.attack,
                region.ampenv.decay,
                region.ampenv.sustain
            );
            result.adsr1 = envelope.adsr1;
            result.adsr2 = envelope.adsr2;
            result.pan = region.pan;
            result.releaseSeconds = region.ampenv.release;
            break;
        }
    }

    const double root = header.originalPitch;
    // A drum plays at its root key with no key scaling, so only the cents shift
    // applies; native drum zones likewise ignore the sample's pitch correction.
    const double tuned =
        percussion
            ? root + shiftCents / 100.0
            : static_cast<double>(std::clamp(key, 0, 127)) +
                  (header.pitchCorrection + shiftCents) / 100.0;
    result.playedKey = static_cast<int>(std::lround(tuned));
    result.fineTuning256 = std::clamp(
        static_cast<int>(
            std::lround((tuned - result.playedKey) * 256.0)
        ),
        -128,
        127
    );
    result.playbackRatio = std::pow(2.0, (tuned - root) / 12.0);
    return result;
}

// Follows the SF2 pitch model that tsf implements: the key is shifted by the
// coarse and fine tuning, then scaled around the root key by scaleTuning.
std::vector<Sf2NoteRegion> SoundFontBank::noteLayers(
    int bankNumber,
    int program,
    int key,
    int velocity
) const {
    std::vector<Sf2NoteRegion> layers;
    if (impl_ == nullptr || impl_->handle == nullptr) {
        return layers;
    }
    const tsf* font = impl_->handle;
    const int presetIndex =
        tsf_get_presetindex(font, bankNumber, program);
    if (presetIndex < 0) {
        return layers;
    }
    const tsf_preset& preset = font->presets[presetIndex];
    const int clampedKey = std::clamp(key, 0, 127);
    const int clampedVelocity = std::clamp(velocity, 1, 127);
    for (int index = 0; index < preset.regionNum; ++index) {
        const tsf_region& region = preset.regions[index];
        if (clampedKey < region.lokey ||
            clampedKey > region.hikey ||
            clampedVelocity < region.lovel ||
            clampedVelocity > region.hivel) {
            continue;
        }
        const bool looping =
            region.loop_mode != TSF_LOOPMODE_NONE &&
            region.loop_start < region.loop_end;

        Sf2NoteRegion result;
        result.span.start = region.offset;
        result.span.end = region.end;
        result.span.loopStart = looping ? region.loop_start : 0;
        // tsf stores the loop end inclusive; the span keeps it exclusive.
        result.span.loopEnd = looping ? region.loop_end + 1 : 0;
        result.span.sourceRate = static_cast<int>(region.sample_rate);
        result.span.rootKey = region.pitch_keycenter;
        result.span.attenuationCentibels =
            static_cast<int>(std::lround(region.attenuation * 10.0F));

        const double root = region.pitch_keycenter;
        const double keyTrack = region.pitch_keytrack / 100.0;
        const double note =
            clampedKey + region.transpose + region.tune / 100.0;
        const double adjusted =
            root + (note - root) * keyTrack;
        result.playedKey = static_cast<int>(std::lround(adjusted));
        result.fineTuning256 = static_cast<int>(
            std::lround((adjusted - result.playedKey) * 256.0)
        );
        result.playbackRatio =
            std::pow(2.0, (adjusted - root) / 12.0);
        const SDspEnvelope envelope = sf2VolumeEnvelopeToSDsp(
            region.ampenv.attack,
            region.ampenv.decay,
            region.ampenv.sustain
        );
        result.adsr1 = envelope.adsr1;
        result.adsr2 = envelope.adsr2;
        result.pan = region.pan;
        result.releaseSeconds = region.ampenv.release;
        layers.push_back(result);
    }
    return layers;
}

bool isSoundFontSamplePath(const std::string& path) {
    return std::string_view(path).starts_with("soundfont:");
}

std::optional<SoundFontSampleAssignment> parseSoundFontSamplePath(
    const std::string& path
) {
    constexpr std::string_view prefix = "soundfont:";
    constexpr int maximumCents = 9'600;
    if (!isSoundFontSamplePath(path)) {
        return std::nullopt;
    }
    const std::string_view body =
        std::string_view(path).substr(prefix.size());
    const std::size_t colon = body.find(':');
    const std::string_view indexText = body.substr(0, colon);
    SoundFontSampleAssignment assignment;
    const auto [indexEnd, indexError] = std::from_chars(
        indexText.data(),
        indexText.data() + indexText.size(),
        assignment.sampleIndex
    );
    if (indexError != std::errc{} ||
        indexEnd != indexText.data() + indexText.size() ||
        assignment.sampleIndex < 0) {
        return std::nullopt;
    }
    if (colon != std::string_view::npos) {
        const std::string_view centsText = body.substr(colon + 1);
        const auto [centsEnd, centsError] = std::from_chars(
            centsText.data(),
            centsText.data() + centsText.size(),
            assignment.cents
        );
        if (centsError != std::errc{} ||
            centsEnd != centsText.data() + centsText.size() ||
            std::abs(assignment.cents) > maximumCents) {
            return std::nullopt;
        }
    }
    return assignment;
}

std::optional<Sf2PresetChoice> soundFontPresetForNote(
    const SoundFontBank& bank,
    bool percussion,
    int gmBank,
    int gmProgram
) {
    if (percussion && bank.hasPreset(128, 0)) {
        return Sf2PresetChoice{128, 0};
    }
    const int program = std::max(0, gmProgram);
    if (bank.hasPreset(gmBank, program)) {
        return Sf2PresetChoice{gmBank, program};
    }
    if (bank.hasPreset(0, program)) {
        return Sf2PresetChoice{0, program};
    }
    return std::nullopt;
}

std::vector<Sf2NoteRegion> soundFontNoteLayers(
    const SoundFontBank& bank,
    bool percussion,
    int gmBank,
    int gmProgram,
    int key,
    int velocity
) {
    const std::optional<Sf2PresetChoice> preset =
        soundFontPresetForNote(bank, percussion, gmBank, gmProgram);
    if (!preset) {
        return {};
    }
    return bank.noteLayers(
        preset->bank,
        preset->program,
        key,
        velocity
    );
}

std::vector<std::int16_t> SoundFontBank::spanPcm(
    const Sf2SampleSpan& span
) const {
    if (impl_ == nullptr || impl_->handle == nullptr ||
        span.end <= span.start) {
        return {};
    }
    // tsf converts shorts to floats with a divisor of 32767.
    const float* pool = impl_->handle->fontSamples;
    const double gain = std::pow(
        10.0,
        -span.attenuationCentibels / 200.0
    );
    std::vector<std::int16_t> pcm(span.end - span.start);
    for (std::size_t index = 0; index < pcm.size(); ++index) {
        const double value =
            std::lround(
                static_cast<double>(pool[span.start + index]) *
                32'767.0
            ) * gain;
        pcm[index] = static_cast<std::int16_t>(
            std::clamp(
                std::lround(value),
                -32'768L,
                32'767L
            )
        );
    }
    return pcm;
}

PcmSample Sf2SampleExtractor::extract(
    const SoundFontBank& bank,
    int bankNumber,
    int program,
    int key,
    int velocity,
    int sampleRate,
    bool percussion,
    int durationMilliseconds
) {
    sampleRate = std::clamp(sampleRate, 4'000, 48'000);
    velocity = std::clamp(velocity, 1, 127);
    const CacheKey cacheKey{
        bank.cacheKey(),
        bankNumber,
        program,
        key,
        velocity,
        sampleRate,
        percussion,
        durationMilliseconds
    };
    {
        std::lock_guard lock(extractionCacheMutex);
        const auto found =
            extractionCache.find(cacheKey);
        if (found != extractionCache.end()) {
            return found->second;
        }
    }

    LoadedContext context = bank.impl_->copy();
    tsf_set_output(
        context.value,
        TSF_MONO,
        sampleRate,
        0.0F
    );
    tsf_set_max_voices(context.value, 64);
    const int presetIndex =
        tsf_get_presetindex(
            context.value,
            percussion ? 128 : bankNumber,
            percussion ? 0 : program
        );
    if (presetIndex < 0) {
        throw std::runtime_error(
            "SoundFont has no preset for bank " +
            std::to_string(bankNumber) +
            " program " +
            std::to_string(program)
        );
    }
    std::vector<std::int16_t> rendered(
        static_cast<std::size_t>(
            static_cast<std::int64_t>(sampleRate) *
            durationMilliseconds / 1000
        )
    );
    if (rendered.empty()) {
        throw std::invalid_argument(
            "SoundFont extraction duration is too short"
        );
    }
    tsf_note_on(
        context.value,
        presetIndex,
        std::clamp(key, 0, 127),
        static_cast<float>(velocity) / 127.0F
    );
    const std::size_t held =
        percussion
            ? std::min<std::size_t>(
                  rendered.size(),
                  static_cast<std::size_t>(
                      sampleRate / 10
                  )
              )
            : std::min<std::size_t>(
                  rendered.size(),
                  static_cast<std::size_t>(
                      sampleRate * 7 / 10
                  )
              );
    tsf_render_short(
        context.value,
        rendered.data(),
        static_cast<int>(held)
    );
    tsf_note_off(
        context.value,
        presetIndex,
        std::clamp(key, 0, 127)
    );
    tsf_render_short(
        context.value,
        rendered.data() + held,
        static_cast<int>(rendered.size() - held),
        TSF_TRUE
    );

    PcmSample sample =
        normalizeAndTrim(
            std::move(rendered),
            sampleRate,
            std::clamp(key, 0, 127),
            percussion,
            100
        );
    {
        std::lock_guard lock(extractionCacheMutex);
        extractionCache.insert_or_assign(
            cacheKey,
            sample
        );
    }
    return sample;
}

PcmSample Sf2SampleExtractor::bakeChord(
    const SoundFontBank& bank,
    const MergedSampleRecipe& recipe,
    int velocity,
    int sampleRate
) {
    sampleRate = std::clamp(sampleRate, 4'000, 48'000);
    LoadedContext context = bank.impl_->copy();
    tsf_set_output(
        context.value,
        TSF_MONO,
        sampleRate
    );
    tsf_set_max_voices(context.value, 64);
    const bool drums = recipe.sourcePercussion;
    const int bankNumber =
        drums ? 128 : std::max(0, recipe.sourceBank);
    const int program =
        drums ? 0 : std::max(0, recipe.sourceProgram);
    const int presetIndex =
        tsf_get_presetindex(
            context.value,
            bankNumber,
            program
        );
    if (presetIndex < 0) {
        throw std::runtime_error(
            "SoundFont has no preset for bank " +
            std::to_string(bankNumber) +
            " program " + std::to_string(program) +
            " required by a merged chord"
        );
    }
    std::vector<std::int16_t> rendered(
        static_cast<std::size_t>(sampleRate)
    );
    for (const int interval :
         recipe.intervalSemitones) {
        if (!tsf_note_on(
                context.value,
                presetIndex,
                std::clamp(
                    recipe.rootPitch + interval,
                    0,
                    127
                ),
                static_cast<float>(
                    std::clamp(velocity, 1, 127)
                ) / 127.0F /
                    std::max<std::size_t>(
                        recipe.intervalSemitones.size(),
                        1
                    )
            )) {
            throw std::runtime_error(
                "SoundFont ran out of chord voices"
            );
        }
    }
    tsf_render_short(
        context.value,
        rendered.data(),
        static_cast<int>(
            rendered.size() * 7 / 10
        )
    );
    tsf_note_off_all(context.value);
    tsf_render_short(
        context.value,
        rendered.data() + rendered.size() * 7 / 10,
        static_cast<int>(
            rendered.size() -
            rendered.size() * 7 / 10
        ),
        TSF_TRUE
    );
    return normalizeAndTrim(
        std::move(rendered),
        sampleRate,
        recipe.rootPitch,
        false,
        100
    );
}

BrrSample Sf2SampleExtractor::extractBrr(
    const SoundFontBank& bank,
    int bankNumber,
    int program,
    int key,
    int velocity,
    int sampleRate,
    bool percussion
) {
    const PcmSample pcm = extract(
        bank,
        bankNumber,
        program,
        key,
        velocity,
        sampleRate,
        percussion
    );
    return BrrEncoder::encode(
        pcm,
        pcm.loopStartSample
    );
}

Sf2PreviewPcm Sf2MidiPreviewRenderer::render(
    const SoundFontBank& bank,
    const SongIR& song,
    int sampleRate,
    std::optional<int> onlyTrackIndex
) {
    sampleRate = std::clamp(sampleRate, 8'000, 96'000);
    LoadedContext context = bank.impl_->copy();
    tsf_set_output(
        context.value,
        TSF_STEREO_INTERLEAVED,
        sampleRate,
        -2.0F
    );
    tsf_set_max_voices(context.value, 256);

    struct Event {
        std::int64_t tick = 0;
        int kind = 0;
        int channel = 0;
        int key = 0;
        int velocity = 0;
        int program = 0;
        int bank = 0;
        int value = 0;
        bool pitchBend = false;
        bool percussion = false;
        double pitchRange = 2.0;
    };
    std::vector<Event> events;
    std::array<int, 16> currentProgram{};
    std::array<int, 16> currentBank{};
    std::array<bool, 16> currentPercussion{};
    currentProgram.fill(-1);
    currentBank.fill(-1);
    currentPercussion.fill(false);
    for (const Track& track : song.tracks) {
        if (onlyTrackIndex.has_value() &&
            track.index != *onlyTrackIndex) {
            continue;
        }
        for (const Note& note : track.notes) {
            events.push_back({
                note.start_tick,
                1,
                note.channel,
                note.pitch,
                note.velocity,
                note.gm_program,
                note.gm_bank,
                0,
                false,
                note.is_percussion
            });
            events.push_back({
                note.start_tick +
                    note.duration_ticks,
                0,
                note.channel,
                note.pitch,
                note.velocity,
                note.gm_program,
                note.gm_bank,
                0,
                false,
                note.is_percussion
            });
        }
    }
    for (const ControllerEvent& controller :
         song.controller_events) {
        if (onlyTrackIndex.has_value() &&
            controller.track != *onlyTrackIndex) {
            continue;
        }
        events.push_back({
            controller.tick,
            2,
            controller.channel,
            0,
            0,
            0,
            0,
            controller.value,
            controller.pitchBend
        });
        if (controller.controller == 0) {
            events.back().value =
                controller.value;
        } else if (controller.controller == 64) {
            events.back().value =
                controller.value;
        }
        events.back().program =
            controller.controller;
        events.back().pitchRange =
            controller.pitchBendRange;
    }
    for (const SustainSpan& sustain :
         song.sustain_spans) {
        if (onlyTrackIndex.has_value() &&
            sustain.track != *onlyTrackIndex) {
            continue;
        }
        events.push_back({
            sustain.start_tick,
            3,
            sustain.channel,
            0,
            0,
            0,
            0,
            127
        });
        events.push_back({
            sustain.end_tick,
            3,
            sustain.channel,
            0,
            0,
            0,
            0,
            0
        });
    }
    std::sort(
        events.begin(),
        events.end(),
        [](const Event& left, const Event& right) {
            if (left.tick != right.tick) {
                return left.tick < right.tick;
            }
            return left.kind < right.kind;
        }
    );

    Sf2PreviewPcm preview;
    preview.sampleRate = sampleRate;
    const double durationSeconds =
        ticksToSeconds(song, song.duration_ticks) + 0.5;
    const std::size_t frames =
        static_cast<std::size_t>(
            std::max(1.0, durationSeconds) *
            sampleRate
        );
    preview.interleavedStereo.resize(frames * 2);
    std::size_t renderedFrames = 0;
    for (const Event& event : events) {
        const std::size_t targetFrames =
            std::min(
                frames,
                static_cast<std::size_t>(
                    ticksToSeconds(song, event.tick) *
                    sampleRate
                )
            );
        if (targetFrames > renderedFrames) {
            tsf_render_short(
                context.value,
                preview.interleavedStereo.data() +
                    renderedFrames * 2,
                static_cast<int>(
                    targetFrames - renderedFrames
                ),
                TSF_FALSE
            );
            renderedFrames = targetFrames;
        }
        const int channel =
            std::clamp(event.channel, 0, 15);
        if (event.kind == 1) {
            const int program =
                std::clamp(
                    event.program < 0
                        ? currentProgram[channel]
                        : event.program,
                    0,
                    127
                );
            if (currentProgram[channel] != program ||
                currentBank[channel] != event.bank ||
                currentPercussion[channel] !=
                    event.percussion) {
                tsf_channel_set_bank(
                    context.value,
                    channel,
                    event.bank
                );
                tsf_channel_set_presetnumber(
                    context.value,
                    channel,
                    program,
                    event.percussion
                );
                currentProgram[channel] = program;
                currentBank[channel] = event.bank;
                currentPercussion[channel] =
                    event.percussion;
            }
            tsf_channel_note_on(
                context.value,
                channel,
                std::clamp(event.key, 0, 127),
                static_cast<float>(
                    std::clamp(event.velocity, 1, 127)
                ) / 127.0F
            );
        } else if (event.kind == 0) {
            tsf_channel_note_off(
                context.value,
                channel,
                std::clamp(event.key, 0, 127)
            );
        } else if (event.kind == 3) {
            tsf_channel_set_sustain(
                context.value,
                channel,
                event.value >= 64
            );
        } else if (event.pitchBend) {
            // tsf maps the wheel onto +/-pitchRange, so the channel range
            // must match the song's RPN 0 sensitivity before the wheel is
            // positioned.
            const double range =
                std::max(0.5, event.pitchRange);
            tsf_channel_set_pitchrange(
                context.value,
                channel,
                static_cast<float>(range)
            );
            const double semitones =
                static_cast<double>(event.value) / 256.0;
            tsf_channel_set_pitchwheel(
                context.value,
                channel,
                std::clamp(
                    static_cast<int>(std::lround(
                        8192.0 +
                        semitones / range * 8192.0
                    )),
                    0,
                    16'383
                )
            );
        } else {
            tsf_channel_midi_control(
                context.value,
                channel,
                event.program,
                std::clamp(event.value, 0, 127)
            );
        }
    }
    if (renderedFrames < frames) {
        tsf_render_short(
            context.value,
            preview.interleavedStereo.data() +
                renderedFrames * 2,
            static_cast<int>(frames - renderedFrames),
            TSF_FALSE
        );
    }
    return preview;
}

void clearSoundFontExtractionCache() {
    std::lock_guard lock(extractionCacheMutex);
    extractionCache.clear();
}

std::shared_ptr<const SoundFontBank> cachedSoundFont(
    const std::string& path
) {
    static std::mutex cacheMutex;
    static std::map<
        std::filesystem::path,
        std::pair<
            std::uint64_t,
            std::shared_ptr<const SoundFontBank>
        >
    > banks;
    if (path.empty()) {
        return {};
    }
    const std::filesystem::path normalized =
        std::filesystem::absolute(path)
            .lexically_normal();
    const std::uint64_t fingerprint =
        soundFontFileFingerprint(normalized);
    std::lock_guard lock(cacheMutex);
    const auto found = banks.find(normalized);
    if (found != banks.end() &&
        found->second.first == fingerprint) {
        return found->second.second;
    }
    auto bank =
        std::make_shared<const SoundFontBank>(
            normalized
        );
    banks.insert_or_assign(
        normalized,
        std::make_pair(fingerprint, bank)
    );
    return bank;
}

} // namespace midi2spc
