#pragma once

#include "midi2spc/BrrCodec.h"
#include "midi2spc/SmartTrimLevel.h"
#include "midi2spc/SoundFontBank.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <optional>

namespace midi2spc {

// Bump when conditioning or BRR encoding changes its output, so entries made
// by an older build are ignored rather than played.
inline constexpr std::uint32_t kSoundFontCacheVersion = 3;

// Identifies a SoundFont by its contents, so a renamed or moved file reuses
// its cache and an edited file gets a new one.
[[nodiscard]] std::uint64_t soundFontContentKey(
    const std::filesystem::path& path
);

// Converted SoundFont samples for one font: each entry is the BRR a native
// sample becomes at one stored rate. sourceFrames is the number of source
// frames kept: the span's length for a full sample, less when a song crops a
// one-shot, so a cropped entry never serves a full-length request. smartTrim
// is the trim level the entry was made with (nullopt for untrimmed), and each
// level is keyed apart from the others and from the untrimmed entry.
class SoundFontCache {
public:
    SoundFontCache(
        const std::filesystem::path& root,
        std::uint64_t fontKey
    );

    [[nodiscard]] std::optional<BrrSample> find(
        const Sf2SampleSpan& span,
        int fineTuning256,
        int adsr1,
        int adsr2,
        int rate,
        std::size_t sourceFrames,
        std::optional<SmartTrimLevel> smartTrim
    ) const;

    // Whether find() would return an entry, checked from the header only.
    [[nodiscard]] bool contains(
        const Sf2SampleSpan& span,
        int fineTuning256,
        int adsr1,
        int adsr2,
        int rate,
        std::size_t sourceFrames,
        std::optional<SmartTrimLevel> smartTrim
    ) const;

    void store(
        const Sf2SampleSpan& span,
        int fineTuning256,
        int adsr1,
        int adsr2,
        int rate,
        std::size_t sourceFrames,
        std::optional<SmartTrimLevel> smartTrim,
        const BrrSample& brr
    ) const;

    [[nodiscard]] const std::filesystem::path& directory() const noexcept;

private:
    std::filesystem::path directory_;
};

struct SoundFontConversionOptions {
    // Highest stored rate for melodic and percussion samples.
    int melodicRateCap = 32'000;
    int percussionRateCap = 32'000;
    // Velocities sampled to find every zone: 3 (1, 64, 127) or 8.
    int velocityLevels = 3;
    // 0 uses every core.
    int workers = 0;
    // Re-convert entries that already exist.
    bool overwrite = false;
    // Trim level of the one-shot entries to store. Nullopt stores whole
    // samples only, which is what an export with trim off reads.
    std::optional<SmartTrimLevel> smartTrim;
};

struct SoundFontConversionProgress {
    std::size_t done = 0;
    std::size_t total = 0;
};

struct SoundFontConversionSummary {
    std::filesystem::path directory;
    std::size_t entries = 0;
    std::size_t written = 0;
    std::size_t reused = 0;
    std::uintmax_t bytes = 0;
    double seconds = 0.0;
    bool cancelled = false;
};

// Converts every sample the font's presets can play, at every rate its keys
// need, and stores the BRR under cacheRoot. Entries that already exist are
// reused unless options.overwrite is set. The progress callback may run on
// any worker thread. Setting *cancel stops after the conversions in flight.
[[nodiscard]] SoundFontConversionSummary convertSoundFont(
    const SoundFontBank& bank,
    const std::filesystem::path& cacheRoot,
    const SoundFontConversionOptions& options,
    const std::function<void(const SoundFontConversionProgress&)>& progress =
        {},
    const std::atomic<bool>* cancel = nullptr
);

} // namespace midi2spc
