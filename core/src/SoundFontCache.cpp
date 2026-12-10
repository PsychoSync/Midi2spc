#include "midi2spc/SoundFontCache.h"

#include "midi2spc/Parallel.h"
#include "midi2spc/SampleConditioning.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <stdexcept>
#include <system_error>
#include <tuple>
#include <vector>

namespace midi2spc {
namespace {

constexpr std::array<char, 4> kEntryMagic = {'M', '2', 'S', 'B'};

// FNV-1a, 64 bit: enough to tell cache keys apart; entries are verified by
// their stored header, not trusted by hash alone.
constexpr std::uint64_t kFnvOffset = 0xCBF29CE484222325ULL;
constexpr std::uint64_t kFnvPrime = 0x100000001B3ULL;

void hashBytes(std::uint64_t& hash, const void* data, std::size_t size) {
    const auto* bytes = static_cast<const unsigned char*>(data);
    for (std::size_t index = 0; index < size; ++index) {
        hash ^= bytes[index];
        hash *= kFnvPrime;
    }
}

template <typename T>
void hashValue(std::uint64_t& hash, T value) {
    hashBytes(hash, &value, sizeof(value));
}

std::uint64_t entryKeyFor(
    const Sf2SampleSpan& span,
    int fineTuning256,
    int adsr1,
    int adsr2,
    int rate,
    std::size_t sourceFrames,
    std::optional<SmartTrimLevel> smartTrim
) {
    std::uint64_t hash = kFnvOffset;
    hashValue(hash, kSoundFontCacheVersion);
    hashValue(hash, static_cast<std::int64_t>(span.start));
    hashValue(hash, static_cast<std::int64_t>(span.end));
    hashValue(hash, static_cast<std::int64_t>(span.loopStart));
    hashValue(hash, static_cast<std::int64_t>(span.loopEnd));
    hashValue(hash, span.sourceRate);
    hashValue(hash, span.rootKey);
    hashValue(hash, span.attenuationCentibels);
    hashValue(hash, fineTuning256);
    hashValue(hash, adsr1);
    hashValue(hash, adsr2);
    hashValue(hash, rate);
    hashValue(hash, static_cast<std::uint8_t>(
        smartTrim ? 1 + static_cast<int>(*smartTrim) : 0
    ));
    // Only a crop changes the key, so full-length entries keep the key they
    // were written with.
    const auto fullFrames = static_cast<std::size_t>(span.end - span.start);
    if (sourceFrames != fullFrames) {
        hashValue(hash, static_cast<std::int64_t>(sourceFrames));
    }
    return hash;
}

std::string hexName(std::uint64_t value) {
    char buffer[17];
    std::snprintf(buffer, sizeof(buffer), "%016llx",
                  static_cast<unsigned long long>(value));
    return buffer;
}

void writeU32(std::ostream& out, std::uint32_t value) {
    const char bytes[4] = {
        static_cast<char>(value & 0xFF),
        static_cast<char>((value >> 8) & 0xFF),
        static_cast<char>((value >> 16) & 0xFF),
        static_cast<char>((value >> 24) & 0xFF),
    };
    out.write(bytes, 4);
}

bool readU32(std::istream& in, std::uint32_t& value) {
    unsigned char bytes[4];
    if (!in.read(reinterpret_cast<char*>(bytes), 4)) {
        return false;
    }
    value = static_cast<std::uint32_t>(bytes[0]) |
            (static_cast<std::uint32_t>(bytes[1]) << 8) |
            (static_cast<std::uint32_t>(bytes[2]) << 16) |
            (static_cast<std::uint32_t>(bytes[3]) << 24);
    return true;
}

// Same loop mapping as the SPC compiler's native sample build, so a cached
// entry is exactly what the compiler would encode.
SourceLoop sourceLoopFor(const Sf2SampleSpan& span) {
    SourceLoop loop;
    loop.loop = span.loopEnd > span.loopStart;
    if (loop.loop) {
        loop.start = span.loopStart - span.start;
        loop.end = span.loopEnd - span.start;
    }
    return loop;
}

// The source frames a stored entry is made from: the whole span, or the
// smart-trimmed span at the given level when the span is a one-shot.
std::vector<std::int16_t> nativeSourcePcm(
    const SoundFontBank& bank,
    const Sf2SampleSpan& span,
    std::optional<SmartTrimLevel> smartTrim
) {
    std::vector<std::int16_t> pcm = bank.spanPcm(span);
    if (smartTrim && !sourceLoopFor(span).loop) {
        pcm = smartTrimOneShot(pcm, span.sourceRate, *smartTrim);
    }
    return pcm;
}

BrrSample encodeNativeSpan(
    const Sf2SampleSpan& span,
    const std::vector<std::int16_t>& pcm,
    int rate
) {
    const PcmSample conditioned = conditionNativeSample(
        pcm,
        span.sourceRate,
        sourceLoopFor(span),
        rate,
        span.rootKey
    );
    return BrrEncoder::encode(conditioned);
}

} // namespace

std::uint64_t soundFontContentKey(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        throw std::runtime_error(
            "Unable to read SoundFont for caching: " + path.string()
        );
    }
    std::uint64_t hash = kFnvOffset;
    std::array<char, 1 << 16> buffer{};
    while (in) {
        in.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        hashBytes(hash, buffer.data(), static_cast<std::size_t>(in.gcount()));
    }
    return hash;
}

SoundFontCache::SoundFontCache(
    const std::filesystem::path& root,
    std::uint64_t fontKey
)
    : directory_(root / hexName(fontKey)) {}

const std::filesystem::path& SoundFontCache::directory() const noexcept {
    return directory_;
}

std::optional<BrrSample> SoundFontCache::find(
    const Sf2SampleSpan& span,
    int fineTuning256,
    int adsr1,
    int adsr2,
    int rate,
    std::size_t sourceFrames,
    std::optional<SmartTrimLevel> smartTrim
) const {
    const std::filesystem::path path =
        directory_ /
        (hexName(entryKeyFor(span, fineTuning256, adsr1, adsr2, rate,
                             sourceFrames, smartTrim)) +
         ".brr");
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return std::nullopt;
    }
    std::array<char, 4> magic{};
    std::uint32_t version = 0;
    std::uint32_t sampleRate = 0;
    std::uint32_t basePitch = 0;
    std::uint32_t loopStartBlock = 0;
    std::uint32_t length = 0;
    if (!in.read(magic.data(), 4) || magic != kEntryMagic ||
        !readU32(in, version) || version != kSoundFontCacheVersion ||
        !readU32(in, sampleRate) || !readU32(in, basePitch) ||
        !readU32(in, loopStartBlock) || !readU32(in, length) ||
        length == 0 || length % 9 != 0) {
        return std::nullopt;
    }
    BrrSample brr;
    brr.sampleRate = static_cast<int>(sampleRate);
    brr.basePitch = static_cast<int>(basePitch);
    brr.loopStartBlock = static_cast<int>(loopStartBlock);
    brr.bytes.resize(length);
    if (!in.read(reinterpret_cast<char*>(brr.bytes.data()),
                 static_cast<std::streamsize>(length))) {
        return std::nullopt;
    }
    return brr;
}

bool SoundFontCache::contains(
    const Sf2SampleSpan& span,
    int fineTuning256,
    int adsr1,
    int adsr2,
    int rate,
    std::size_t sourceFrames,
    std::optional<SmartTrimLevel> smartTrim
) const {
    const std::filesystem::path path =
        directory_ /
        (hexName(entryKeyFor(span, fineTuning256, adsr1, adsr2, rate,
                             sourceFrames, smartTrim)) +
         ".brr");
    std::ifstream in(path, std::ios::binary);
    if (!in) {
        return false;
    }
    std::array<char, 4> magic{};
    std::uint32_t version = 0;
    std::uint32_t header[3] = {};
    std::uint32_t length = 0;
    if (!in.read(magic.data(), 4) || magic != kEntryMagic ||
        !readU32(in, version) || version != kSoundFontCacheVersion ||
        !readU32(in, header[0]) || !readU32(in, header[1]) ||
        !readU32(in, header[2]) || !readU32(in, length) ||
        length == 0 || length % 9 != 0) {
        return false;
    }
    std::error_code error;
    const std::uintmax_t fileSize = std::filesystem::file_size(path, error);
    return !error && fileSize == 24 + static_cast<std::uintmax_t>(length);
}

void SoundFontCache::store(
    const Sf2SampleSpan& span,
    int fineTuning256,
    int adsr1,
    int adsr2,
    int rate,
    std::size_t sourceFrames,
    std::optional<SmartTrimLevel> smartTrim,
    const BrrSample& brr
) const {
    std::filesystem::create_directories(directory_);
    const std::filesystem::path path =
        directory_ /
        (hexName(entryKeyFor(span, fineTuning256, adsr1, adsr2, rate,
                             sourceFrames, smartTrim)) +
         ".brr");
    // Write beside the final name and rename, so a reader never sees a
    // partly written entry.
    std::filesystem::path temporary = path;
    temporary += ".tmp";
    {
        std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
        out.write(kEntryMagic.data(), 4);
        writeU32(out, kSoundFontCacheVersion);
        writeU32(out, static_cast<std::uint32_t>(brr.sampleRate));
        writeU32(out, static_cast<std::uint32_t>(brr.basePitch));
        writeU32(out, static_cast<std::uint32_t>(brr.loopStartBlock));
        writeU32(out, static_cast<std::uint32_t>(brr.bytes.size()));
        out.write(reinterpret_cast<const char*>(brr.bytes.data()),
                  static_cast<std::streamsize>(brr.bytes.size()));
        if (!out) {
            throw std::runtime_error(
                "Unable to write SoundFont cache entry: " + path.string()
            );
        }
    }
    std::filesystem::rename(temporary, path);
}

SoundFontConversionSummary convertSoundFont(
    const SoundFontBank& bank,
    const std::filesystem::path& cacheRoot,
    const SoundFontConversionOptions& options,
    const std::function<void(const SoundFontConversionProgress&)>& progress,
    const std::atomic<bool>* cancel
) {
    const auto started = std::chrono::steady_clock::now();
    SoundFontConversionSummary summary;
    const SoundFontCache cache(cacheRoot, soundFontContentKey(bank.path()));
    summary.directory = cache.directory();

    // Every distinct native sample, and every stored rate its keys can ask
    // for. The rate depends only on the playback ratio and the rate cap, and
    // a song's rate is always one of these, so each song finds its entry.
    struct Group {
        Sf2SampleSpan span;
        int fineTuning256 = 0;
        int adsr1 = 0;
        int adsr2 = 0;
        std::set<int> rates;
    };
    std::map<std::tuple<Sf2SampleSpan, int, int, int>, Group> groups;
    std::vector<int> velocities = {1, 64, 127};
    if (options.velocityLevels >= 8) {
        velocities = {1, 18, 36, 54, 72, 90, 108, 127};
    }
    for (const SoundFontPreset& preset : bank.presets()) {
        const int cap = preset.bank == 128
                            ? options.percussionRateCap
                            : options.melodicRateCap;
        for (int key = 0; key < 128; ++key) {
            for (const int velocity : velocities) {
                for (const Sf2NoteRegion& region :
                     bank.noteLayers(
                         preset.bank,
                         preset.program,
                         key,
                         velocity
                     )) {
                    const auto id = std::make_tuple(
                        region.span,
                        region.fineTuning256,
                        region.adsr1,
                        region.adsr2
                    );
                    auto [found, inserted] = groups.try_emplace(id);
                    Group& group = found->second;
                    if (inserted) {
                        group.span = region.span;
                        group.fineTuning256 = region.fineTuning256;
                        group.adsr1 = region.adsr1;
                        group.adsr2 = region.adsr2;
                    }
                    group.rates.insert(requiredSampleRate(
                        region.span.sourceRate,
                        region.playbackRatio,
                        cap
                    ));
                }
            }
        }
    }

    struct Job {
        const Group* group = nullptr;
        int rate = 0;
        std::optional<SmartTrimLevel> smartTrim;
    };
    std::vector<Job> jobs;
    for (const auto& [id, group] : groups) {
        // With a trim level, a one-shot is stored trimmed at that level and
        // every other sample whole, which is what an export at that setting
        // reads. Without one, every sample is stored whole.
        const bool oneShot = group.span.loopEnd <= group.span.loopStart;
        const std::optional<SmartTrimLevel> smartTrim =
            oneShot ? options.smartTrim : std::nullopt;
        for (const int rate : group.rates) {
            jobs.push_back({&group, rate, smartTrim});
        }
    }
    // Long samples first, so the last workers do not wait on one big job.
    std::sort(jobs.begin(), jobs.end(), [](const Job& left, const Job& right) {
        return (left.group->span.end - left.group->span.start) >
               (right.group->span.end - right.group->span.start);
    });
    summary.entries = jobs.size();

    std::atomic<std::size_t> written{0};
    std::atomic<std::size_t> reused{0};
    std::atomic<std::size_t> done{0};
    std::atomic<bool> stopped{false};
    std::mutex progressMutex;
    parallelFor(
        jobs.size(),
        true,
        options.workers,
        [&](std::size_t index) {
            if (stopped.load() ||
                (cancel != nullptr && cancel->load())) {
                stopped = true;
                return;
            }
            const Job& job = jobs[index];
            const Group& group = *job.group;
            const std::vector<std::int16_t> pcm =
                nativeSourcePcm(bank, group.span, job.smartTrim);
            const auto kept = pcm.size();
            if (!options.overwrite &&
                cache.find(group.span, group.fineTuning256, group.adsr1,
                           group.adsr2, job.rate, kept, job.smartTrim)) {
                ++reused;
            } else {
                cache.store(
                    group.span,
                    group.fineTuning256,
                    group.adsr1,
                    group.adsr2,
                    job.rate,
                    kept,
                    job.smartTrim,
                    encodeNativeSpan(group.span, pcm, job.rate)
                );
                ++written;
            }
            const std::size_t finished = ++done;
            if (progress) {
                std::lock_guard lock(progressMutex);
                progress(SoundFontConversionProgress{
                    finished,
                    jobs.size(),
                });
            }
        }
    );

    summary.written = written.load();
    summary.reused = reused.load();
    summary.cancelled = stopped.load();
    std::error_code error;
    for (const auto& entry :
         std::filesystem::directory_iterator(summary.directory, error)) {
        if (entry.path().extension() == ".brr") {
            summary.bytes += entry.file_size(error);
        }
    }
    summary.seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - started
    ).count();
    return summary;
}

} // namespace midi2spc
