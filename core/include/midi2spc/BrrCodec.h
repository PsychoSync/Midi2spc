#pragma once

#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace midi2spc {

struct PcmSample {
    int sampleRate = 16'000;
    int basePitch = 60;
    bool loop = true;
    int loopStartSample = 0;
    int priority = 0;
    std::vector<std::int16_t> samples;
};

struct BrrSample {
    int sampleRate = 16'000;
    int basePitch = 60;
    int priority = 0;
    int loopStartBlock = 0;
    int adsr1 = 0x8F;
    int adsr2 = 0xE0;
    int gain = 0;
    int tuning = 0;
    int subtuning = 0;
    // External edited samples use their root key rather than AddmusicK's tuning word.
    bool pitchPercussionFromRoot = false;
    // Halve the pitch (one octave down) until it fits the 14-bit pitch
    // register, as the procedural synth needs for high notes.
    bool autoOctaveClamp = false;
    std::vector<std::uint8_t> bytes;

    [[nodiscard]] std::uint16_t tuningMultiplier() const noexcept {
        return static_cast<std::uint16_t>(
            (static_cast<std::uint16_t>(
                 tuning
             ) << 8) |
            static_cast<std::uint16_t>(
                subtuning
            )
        );
    }
};

// Reads a BRR file in the AddmusicK layout: a 2-byte loop offset, then 9-byte blocks. A
// "-root<key>.brr" suffix sets the base pitch, which is how Midi2spc keeps an edited sample's root key.
[[nodiscard]] BrrSample readBrrFile(const std::filesystem::path& path);

struct AddmusicKSampleInfo {
    std::string relativePath;
    std::string displayName;
    std::vector<std::string> categories;
    std::size_t byteCount = 0;
    int rootPitch = 60;
    int loopStartBlock = 0;
};

class WavCodec {
public:
    [[nodiscard]] static PcmSample readMono(const std::filesystem::path& path);
};

class BrrEncoder {
public:
    [[nodiscard]] static std::vector<std::int16_t> gaussianPreEmphasis(
        const std::vector<std::int16_t>& samples
    );
    // The largest magnitude gaussianPreEmphasis computes before it clamps to
    // 16 bits. Above 32767, the encoder clips, so tracker samples scale down
    // first.
    [[nodiscard]] static double gaussianPreEmphasisPeak(
        const std::vector<std::int16_t>& samples
    );

    // `historyFreeBlocks` lists the blocks a voice can start decoding at (a
    // 9xx offset). Each is encoded with filter 0, like block 0, because the
    // S-DSP keeps the previous note's decoder history across key-on.
    [[nodiscard]] static BrrSample encode(
        const PcmSample& sample,
        int loopStartSample = -1,
        const std::vector<int>& historyFreeBlocks = {}
    );

    // BRR bytes that encode() produces for a sample of this many frames: 9
    // bytes per 16-frame block, whatever the audio contains.
    [[nodiscard]] static std::size_t encodedBytes(std::size_t frames);
};

class SampleBank {
public:
    void loadAddmusicKPack(const std::filesystem::path& root);
    void addSource(int midiPitch, PcmSample sample);
    void addBakedSource(int bakedSampleId, PcmSample sample);

    [[nodiscard]] PcmSample sourceForPitch(int midiPitch) const;
    [[nodiscard]] PcmSample sourceForBakedSample(
        int bakedSampleId,
        int midiPitch
    ) const;

    [[nodiscard]] static PcmSample fallback(int midiPitch, int variant = 0);
    [[nodiscard]] static PcmSample universalPlaceholder();
    [[nodiscard]] std::optional<BrrSample> addmusicKSample(
        const std::string& relativePath
    ) const;
    [[nodiscard]] const std::vector<AddmusicKSampleInfo>&
    addmusicKCatalog() const noexcept;
    [[nodiscard]] std::optional<std::string>
    bestAddmusicKMatch(
        const std::string& instrumentName,
        int gmProgram,
        int preferredPitch = 60
    ) const;
    [[nodiscard]] std::optional<std::string>
    octaveVariant(
        const std::string& relativePath,
        int midiPitch
    ) const;
    [[nodiscard]] std::optional<std::string>
    bestDrumSample(
        int midiNote,
        const std::string& drumName
    ) const;

private:
    std::map<int, PcmSample> sources_;
    std::map<int, PcmSample> bakedSources_;
    std::map<std::string, BrrSample> addmusicKSamples_;
    std::vector<AddmusicKSampleInfo> addmusicKCatalog_;
};

[[nodiscard]] int brrPitchWord(
    const BrrSample& sample,
    int midiPitch,
    double semitoneOffset = 0.0,
    bool fixedPercussionPitch = false
);

} // namespace midi2spc
