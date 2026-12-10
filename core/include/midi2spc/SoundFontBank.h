#pragma once

#include "midi2spc/BrrCodec.h"
#include "midi2spc/SongIR.h"

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace midi2spc {

struct SoundFontPreset {
    int index = 0;
    int bank = 0;
    int program = 0;
    std::string name;
};

// One SoundFont sample exactly as the zone references it. Two notes with equal
// spans play the same audio, so they share one BRR sample.
struct Sf2SampleSpan {
    std::uint32_t start = 0;      // first frame in the SoundFont sample pool
    std::uint32_t end = 0;        // one past the last frame
    std::uint32_t loopStart = 0;  // absolute, inclusive
    std::uint32_t loopEnd = 0;    // absolute, exclusive; ==loopStart when not looping
    int sourceRate = 0;
    int rootKey = 60;
    int attenuationCentibels = 0; // zone initialAttenuation, applied to the PCM
    auto operator<=>(const Sf2SampleSpan&) const = default;
};

// How one (preset, key, velocity) note plays its zone's sample.
struct Sf2NoteRegion {
    Sf2SampleSpan span;
    int playedKey = 60;          // MIDI key fed to the S-DSP pitch formula
    int fineTuning256 = 0;       // remaining tuning, 1/256 semitone, signed
    double playbackRatio = 1.0;  // output frequency / source frequency
    int adsr1 = 0x8F;            // S-DSP envelope for the zone's volume envelope
    int adsr2 = 0xE0;
    double pan = 0.0;            // zone pan, -0.5 (left) to 0.5 (right)
    double releaseSeconds = 0.0; // volume envelope release time
};

// One entry of the SoundFont's sample header table (shdr), with the EOS
// terminator excluded. start, end and the loop points are absolute frame
// indices into the sample pool, as the file states them.
struct Sf2SampleHeader {
    int index = 0;
    std::string name;
    std::uint32_t start = 0;
    std::uint32_t end = 0;
    std::uint32_t loopStart = 0;
    std::uint32_t loopEnd = 0;
    int sampleRate = 0;
    int originalPitch = 60;
    int pitchCorrection = 0;  // cents
    int sampleType = 0;
};

// A sample that a preset's zones reference, with the key its zone plays it at.
struct Sf2PresetSample {
    int sampleIndex = -1;
    int rootKey = 60;
};

// A sample assignment for a track or drum: "soundfont:<sampleIndex>" or
// "soundfont:<sampleIndex>:<cents>". The cents shift the pitch; zero is none.
struct SoundFontSampleAssignment {
    int sampleIndex = -1;
    int cents = 0;
};

// Whether a track or drum assignment names a SoundFont sample rather than a
// bundled BRR sample.
[[nodiscard]] bool isSoundFontSamplePath(const std::string& path);

// Parses "soundfont:<sampleIndex>[:<cents>]". Empty when the text is not that
// form. The index is not checked against a font; see sampleHeaders().
// Cents are a signed integer within +/-9600.
[[nodiscard]] std::optional<SoundFontSampleAssignment> parseSoundFontSamplePath(
    const std::string& path
);

class SoundFontBank;

// The preset a note plays. Percussion uses the GM drum preset (bank 128,
// program 0) when the font has one. Otherwise the note's bank and program
// are used, and a bank the font lacks falls back to bank 0 with the same
// program, as General MIDI synths do. Empty when the font has neither.
struct Sf2PresetChoice {
    int bank = 0;
    int program = 0;
};

[[nodiscard]] std::optional<Sf2PresetChoice> soundFontPresetForNote(
    const SoundFontBank& bank,
    bool percussion,
    int gmBank,
    int gmProgram
);

// The layers that sound for a note: one voice per returned region, in the
// order tsf plays them. Empty when no preset or zone covers the note.
[[nodiscard]] std::vector<Sf2NoteRegion> soundFontNoteLayers(
    const SoundFontBank& bank,
    bool percussion,
    int gmBank,
    int gmProgram,
    int key,
    int velocity
);

// Parsed SoundFont shared by every compile of the same file, re-read when the
// file changes. Empty path gives null.
[[nodiscard]] std::shared_ptr<const SoundFontBank> cachedSoundFont(
    const std::string& path
);

class SoundFontBank {
public:
    explicit SoundFontBank(
        const std::filesystem::path& path
    );
    ~SoundFontBank();

    SoundFontBank(const SoundFontBank&) = delete;
    SoundFontBank& operator=(const SoundFontBank&) = delete;
    SoundFontBank(SoundFontBank&&) noexcept;
    SoundFontBank& operator=(SoundFontBank&&) noexcept;

    [[nodiscard]] bool hasPreset(int bank, int program) const;
    [[nodiscard]] const std::filesystem::path& path() const noexcept;
[[nodiscard]] std::uint64_t cacheKey() const noexcept;
    [[nodiscard]] const std::vector<SoundFontPreset>& presets() const noexcept;
    // Empty for a font whose samples are compressed (SF3), since its frame
    // indices refer to the decoded pool and cannot be read from the file.
    [[nodiscard]] const std::vector<Sf2SampleHeader>& sampleHeaders() const noexcept;
    // The distinct samples the preset's zones reference, in zone order. Empty
    // when the preset is missing.
    [[nodiscard]] std::vector<Sf2PresetSample> presetSamples(
        int bank,
        int program
    ) const;
    // The index of the sample whose range holds the span, or -1.
    [[nodiscard]] int sampleIndexOf(const Sf2SampleSpan& span) const;
    // Estimated pitch of a sample from its PCM, or empty when the sample is
    // unpitched (noise) or too short to measure.
    [[nodiscard]] std::optional<double> sampleFundamentalHz(
        int sampleIndex
    ) const;
    // The region an explicit sample plays for a note. A melodic note plays its
    // key, shifted by the header's pitch correction and shiftCents; a percussion
    // note plays the root key, shifted by shiftCents only. The loop, envelope,
    // pan and attenuation come from the zone of `preset` that uses the sample,
    // or the header's loop points with the SF2 default envelope when no zone
    // does. Empty for a sample index out of range.
    [[nodiscard]] std::optional<Sf2NoteRegion> sampleRegion(
        int sampleIndex,
        std::optional<Sf2PresetChoice> preset,
        bool percussion,
        int key,
        int shiftCents
    ) const;

    // Every zone of the preset whose key and velocity ranges contain the note,
    // in zone order. Each is one layer, and tsf plays all of them.
    [[nodiscard]] std::vector<Sf2NoteRegion> noteLayers(
        int bank,
        int program,
        int key,
        int velocity
    ) const;
    // Sample PCM as 16-bit mono, with the span's attenuation applied.
    [[nodiscard]] std::vector<std::int16_t> spanPcm(
        const Sf2SampleSpan& span
    ) const;

private:
    class Impl;
    std::shared_ptr<Impl> impl_;

    friend class Sf2SampleExtractor;
    friend class Sf2MidiPreviewRenderer;
};


// Changes whenever the file's size or modification time changes, so caches
// keyed by it never serve audio from an older version of the same path.
[[nodiscard]] std::uint64_t soundFontFileFingerprint(
    const std::filesystem::path& path
);


class Sf2SampleExtractor {
public:
    static PcmSample extract(
        const SoundFontBank& bank,
        int bankNumber,
        int program,
        int key,
        int velocity,
        int sampleRate,
        bool percussion,
        int durationMilliseconds = 900
    );

    static PcmSample bakeChord(
        const SoundFontBank& bank,
        const MergedSampleRecipe& recipe,
        int velocity,
        int sampleRate
    );

    static BrrSample extractBrr(
        const SoundFontBank& bank,
        int bankNumber,
        int program,
        int key,
        int velocity,
        int sampleRate,
        bool percussion
    );
};

struct Sf2PreviewPcm {
    int sampleRate = 32'000;
    std::vector<std::int16_t> interleavedStereo;
};

class Sf2MidiPreviewRenderer {
public:
    [[nodiscard]] static Sf2PreviewPcm render(
        const SoundFontBank& bank,
        const SongIR& song,
        int sampleRate = 32'000,
        std::optional<int> onlyTrackIndex = std::nullopt
    );
};

void clearSoundFontExtractionCache();

} // namespace midi2spc
