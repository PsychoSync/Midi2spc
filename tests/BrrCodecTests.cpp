#include "midi2spc/BrrCodec.h"
#include "midi2spc/Compiler.h"
#include "midi2spc/SDspModel.h"
#include "midi2spc/SampleConditioning.h"
#include "spc.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <numbers>
#include <optional>
#include <utility>
#include <vector>

namespace {

// Decodes BRR blocks with the S-DSP rules (same arithmetic as snes_spc's
// SPC_DSP::decode_brr), so the tests check what the hardware will play.
std::vector<std::int16_t> decodeBrrForTest(
    const std::vector<std::uint8_t>& bytes
) {
    std::vector<std::int16_t> decoded;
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

} // namespace

TEST_CASE("BRR predictor filters track tonal material closely",
          "[brr][quality]") {
    midi2spc::PcmSample source;
    source.sampleRate = 16'000;
    source.loop = false;
    for (int index = 0; index < 640; ++index) {
        source.samples.push_back(static_cast<std::int16_t>(
            std::lround(
                12'000.0 *
                std::sin(2.0 * std::numbers::pi * 1000.0 * index / 16'000.0)
            )
        ));
    }

    const midi2spc::BrrSample encoded =
        midi2spc::BrrEncoder::encode(source);
    const std::vector<std::int16_t> decoded =
        decodeBrrForTest(encoded.bytes);

    REQUIRE(decoded.size() == source.samples.size());
    double signal = 0.0;
    double noise = 0.0;
    for (std::size_t index = 64; index < decoded.size(); ++index) {
        const double reference = source.samples[index];
        const double error = decoded[index] - reference;
        signal += reference * reference;
        noise += error * error;
    }
    REQUIRE(10.0 * std::log10(signal / noise) > 30.0);
}

TEST_CASE("Looped samples keep their exact period after conditioning",
          "[sample][loop]") {
    // Three cycles of a 51-sample wave: the loop is 153 samples. Rounding it to
    // 16-sample blocks would make it 144 or 160 samples, an audible pitch error.
    std::vector<std::int16_t> pcm(1000);
    for (std::size_t index = 0; index < pcm.size(); ++index) {
        pcm[index] = static_cast<std::int16_t>(std::lround(
            10'000.0 *
            std::sin(2.0 * std::numbers::pi * index / 51.0)
        ));
    }
    const midi2spc::SourceLoop loop{true, 100, 253};

    const midi2spc::PcmSample conditioned =
        midi2spc::conditionNativeSample(pcm, 13'379, loop, 13'379, 60);

    REQUIRE(conditioned.loop);
    REQUIRE(conditioned.samples.size() % 16 == 0);
    REQUIRE(conditioned.loopStartSample % 16 == 0);
    const double loopSeconds =
        static_cast<double>(
            conditioned.samples.size() -
            conditioned.loopStartSample
        ) / conditioned.sampleRate;
    REQUIRE(loopSeconds == Catch::Approx(153.0 / 13'379.0).epsilon(1e-3));
}

TEST_CASE("A loop shorter than one BRR block is tiled, not dropped",
          "[sample][loop]") {
    // The Super Small Font's upper piano zone loops 15 source frames, less than
    // one 16-sample block. Dropping that loop left a 9 ms one-shot.
    std::vector<std::int16_t> pcm(100);
    for (std::size_t index = 0; index < pcm.size(); ++index) {
        pcm[index] = static_cast<std::int16_t>(std::lround(
            10'000.0 * std::sin(2.0 * std::numbers::pi * index / 15.0)
        ));
    }
    const midi2spc::SourceLoop loop{true, 50, 65};

    const midi2spc::PcmSample conditioned =
        midi2spc::conditionNativeSample(pcm, 11'025, loop, 32'000, 78);

    REQUIRE(conditioned.loop);
    REQUIRE(conditioned.sampleRate == 11'025);
    REQUIRE(conditioned.samples.size() % 16 == 0);
    REQUIRE(conditioned.loopStartSample % 16 == 0);
    const std::size_t loopBegin =
        static_cast<std::size_t>(conditioned.loopStartSample);
    const std::size_t loopFrames = conditioned.samples.size() - loopBegin;
    REQUIRE(loopFrames % 16 == 0);
    REQUIRE(loopFrames % 15 == 0);
    for (std::size_t index = loopBegin; index + 15 < conditioned.samples.size(); ++index) {
        REQUIRE(conditioned.samples[index] == conditioned.samples[index + 15]);
    }
}

TEST_CASE("Loops keep their period when the target rate is above the source",
          "[sample][loop]") {
    // A 33-sample cycle stored for a 32 kHz target from an 11.025 kHz source.
    // Rounding to whole blocks at the source rate would make it 32 samples.
    std::vector<std::int16_t> pcm(1000);
    for (std::size_t index = 0; index < pcm.size(); ++index) {
        pcm[index] = static_cast<std::int16_t>(std::lround(
            10'000.0 * std::sin(2.0 * std::numbers::pi * index / 33.0)
        ));
    }
    const midi2spc::SourceLoop loop{true, 100, 133};

    const midi2spc::PcmSample conditioned =
        midi2spc::conditionNativeSample(pcm, 11'025, loop, 32'000, 64);

    REQUIRE(conditioned.loop);
    const double loopSeconds =
        static_cast<double>(
            conditioned.samples.size() -
            conditioned.loopStartSample
        ) / conditioned.sampleRate;
    REQUIRE(loopSeconds == Catch::Approx(33.0 / 11'025.0).epsilon(1e-3));
}

TEST_CASE("Stored sample rate follows the highest playback ratio",
          "[sample][rate]") {
    REQUIRE(midi2spc::requiredSampleRate(13'379, 1.0) == 13'379);
    REQUIRE(midi2spc::requiredSampleRate(44'100, 1.0) == 32'000);
    const int reduced = midi2spc::requiredSampleRate(44'100, 4.0);
    REQUIRE(reduced >= 4'000);
    REQUIRE(reduced <= 9'000);
}

TEST_CASE("Smart trim removes leading silence and a decaying tail with a fade",
          "[sample][trim]") {
    constexpr int rate = 16'000;
    constexpr std::size_t onset = 4'000;
    std::vector<std::int16_t> pcm(2 * rate, 0);
    for (std::size_t index = onset; index < pcm.size(); ++index) {
        // A 440 Hz tone that falls 60 dB per second after its onset.
        const double seconds = static_cast<double>(index - onset) / rate;
        pcm[index] = static_cast<std::int16_t>(std::lround(
            20'000.0 * std::pow(10.0, -3.0 * seconds) *
            std::sin(2.0 * std::numbers::pi * 440.0 * seconds)
        ));
    }

    const std::vector<std::int16_t> trimmed =
        midi2spc::smartTrimOneShot(pcm, rate, midi2spc::SmartTrimLevel::Balanced);

    const auto audible = std::find_if(
        trimmed.begin(),
        trimmed.end(),
        [](std::int16_t value) { return std::abs(value) >= 33; }
    );
    REQUIRE(audible != trimmed.end());
    REQUIRE(audible - trimmed.begin() <= rate / 500);
    // The tone is 40 dB down at 0.67 s, so the cut lands a little after it.
    REQUIRE(trimmed.size() > 10'000);
    REQUIRE(trimmed.size() < 11'000);
    REQUIRE(trimmed.back() == 0);
}

namespace {

void appendTone(
    std::vector<std::int16_t>& pcm,
    int rate,
    double seconds,
    double amplitude
) {
    const auto count = static_cast<std::size_t>(seconds * rate);
    for (std::size_t index = 0; index < count; ++index) {
        const double time = static_cast<double>(index) / rate;
        pcm.push_back(static_cast<std::int16_t>(std::lround(
            amplitude * std::sin(2.0 * std::numbers::pi * 440.0 * time)
        )));
    }
}

} // namespace

TEST_CASE("Aggressive smart trim cuts a decaying one-shot shorter than Safe",
          "[sample][trim]") {
    constexpr int rate = 16'000;
    std::vector<std::int16_t> pcm;
    // A 440 Hz tone that falls 60 dB per second from its first sample.
    for (std::size_t index = 0; index < 2 * rate; ++index) {
        const double seconds = static_cast<double>(index) / rate;
        pcm.push_back(static_cast<std::int16_t>(std::lround(
            20'000.0 * std::pow(10.0, -3.0 * seconds) *
            std::sin(2.0 * std::numbers::pi * 440.0 * seconds)
        )));
    }

    const std::vector<std::int16_t> safe = midi2spc::smartTrimOneShot(
        pcm,
        rate,
        midi2spc::SmartTrimLevel::Safe
    );
    const std::vector<std::int16_t> aggressive = midi2spc::smartTrimOneShot(
        pcm,
        rate,
        midi2spc::SmartTrimLevel::Aggressive
    );
    REQUIRE(!aggressive.empty());
    REQUIRE(aggressive.size() < safe.size());
}

TEST_CASE("Safe smart trim keeps a -45 dB tail that Balanced cuts",
          "[sample][trim]") {
    constexpr int rate = 16'000;
    std::vector<std::int16_t> pcm;
    appendTone(pcm, rate, 0.5, 20'000.0);
    appendTone(pcm, rate, 0.5, 20'000.0 * std::pow(10.0, -45.0 / 20.0));
    pcm.resize(pcm.size() + rate / 2, 0);

    const std::vector<std::int16_t> safe = midi2spc::smartTrimOneShot(
        pcm,
        rate,
        midi2spc::SmartTrimLevel::Safe
    );
    const std::vector<std::int16_t> balanced = midi2spc::smartTrimOneShot(
        pcm,
        rate,
        midi2spc::SmartTrimLevel::Balanced
    );
    REQUIRE(safe.size() > 15'000);
    REQUIRE(balanced.size() < 9'000);
}

TEST_CASE("SoundFont volume envelope maps to S-DSP ADSR registers",
          "[sample][envelope]") {
    const midi2spc::SDspEnvelope instant =
        midi2spc::sf2VolumeEnvelopeToSDsp(0.0, 0.0, 1.0);
    REQUIRE((instant.adsr1 & 0x80) != 0);
    REQUIRE((instant.adsr1 & 0x0F) == 15);
    REQUIRE((instant.adsr2 >> 5) == 7);
    REQUIRE((instant.adsr2 & 0x1F) == 0);

    const midi2spc::SDspEnvelope quiet =
        midi2spc::sf2VolumeEnvelopeToSDsp(0.16, 0.5, 0.25);
    REQUIRE((quiet.adsr1 & 0x0F) == 7);
    REQUIRE((quiet.adsr2 >> 5) == 1);

    // A 10 s decay to a silent sustain holds the decay at full level, and
    // the sustain rate carries it to silence.
    const midi2spc::SDspEnvelope silent =
        midi2spc::sf2VolumeEnvelopeToSDsp(0.0, 10.0, 1e-5);
    REQUIRE((silent.adsr2 >> 5) == 7);
    REQUIRE((silent.adsr2 & 0x1F) != 0);
}

TEST_CASE("BRR encoder emits loop-aligned 16-sample blocks",
          "[brr][samples]") {
    midi2spc::PcmSample source;
    source.sampleRate = 16'000;
    source.basePitch = 60;
    source.loop = true;
    for (std::size_t index = 0; index < 37; ++index) {
        source.samples.push_back(
            static_cast<std::int16_t>(
                static_cast<int>(index % 9 - 4) * 2'000
            )
        );
    }

    const midi2spc::BrrSample encoded =
        midi2spc::BrrEncoder::encode(source, 18);

    REQUIRE(encoded.bytes.size() == 27);
    REQUIRE((encoded.bytes[0] & 0x01) == 0);
    REQUIRE((encoded.bytes[9] & 0x02) == 0);
    REQUIRE((encoded.bytes[18] & 0x01) != 0);
    REQUIRE((encoded.bytes[18] & 0x02) != 0);
    REQUIRE(encoded.loopStartBlock == 1);
}

TEST_CASE("The first BRR block uses filter 0, so key-on history cannot change it",
          "[brr][samples]") {
    // Near full-scale tonal material: with a prediction filter, the first
    // block would overshoot and wrap if the voice carried a loud history
    // over from its previous note.
    midi2spc::PcmSample source;
    source.sampleRate = 16'000;
    source.basePitch = 60;
    source.loop = true;
    for (std::size_t index = 0; index < 64; ++index) {
        source.samples.push_back(static_cast<std::int16_t>(
            30'000.0 * std::sin(2.0 * std::numbers::pi * index / 16.0)
        ));
    }

    const midi2spc::BrrSample encoded =
        midi2spc::BrrEncoder::encode(source);

    REQUIRE((encoded.bytes[0] & 0x0C) == 0);
}

TEST_CASE("9xx offset blocks are encoded with filter 0 without changing the layout",
          "[brr][samples]") {
    midi2spc::PcmSample source;
    source.sampleRate = 16'000;
    source.basePitch = 60;
    source.loop = true;
    for (std::size_t index = 0; index < 160; ++index) {
        source.samples.push_back(static_cast<std::int16_t>(
            20'000.0 * std::sin(2.0 * std::numbers::pi * index / 23.0)
        ));
    }

    const midi2spc::BrrSample plain =
        midi2spc::BrrEncoder::encode(source);
    const midi2spc::BrrSample offsets =
        midi2spc::BrrEncoder::encode(source, -1, {4, 99, -1});

    REQUIRE(offsets.bytes.size() == plain.bytes.size());
    // The default encode picks a prediction filter here, so the check below
    // shows the flag changed the block.
    REQUIRE((plain.bytes[4 * 9] & 0x0C) != 0);
    REQUIRE((offsets.bytes[4 * 9] & 0x0C) == 0);
    REQUIRE(offsets.loopStartBlock == plain.loopStartBlock);
}

TEST_CASE("SampleBank loads AddmusicK BRR pack metadata and bytes",
          "[brr][addmusick][bundled]") {
    midi2spc::SampleBank bank;
    bank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);

    REQUIRE(bank.addmusicKCatalog().size() == 651);
    const auto acoustic =
        std::find_if(
            bank.addmusicKCatalog().begin(),
            bank.addmusicKCatalog().end(),
            [](const midi2spc::AddmusicKSampleInfo& info) {
                return info.relativePath ==
                       "Drum Kit/Acoustic/Kick Dry.brr";
            }
        );
    REQUIRE(acoustic != bank.addmusicKCatalog().end());
    REQUIRE(acoustic->categories ==
            std::vector<std::string>(
                {"Drum Kit", "Acoustic"}
            ));
    const std::optional<midi2spc::BrrSample> sample =
        bank.addmusicKSample("Air/Bassoon.brr");
    REQUIRE(sample.has_value());
    REQUIRE(sample->bytes.size() == 900);
    REQUIRE(sample->loopStartBlock == 88);
    REQUIRE(sample->adsr1 == 0x8E);
    REQUIRE(sample->adsr2 == 0x68);
    REQUIRE(sample->gain == 0xA0);
    REQUIRE(sample->tuning == 0x06);
    REQUIRE(sample->subtuning == 0x00);
}

TEST_CASE("SampleBank resolves edited BRR files by absolute path with their root key",
    "[brr][addmusick][exchange]") {
    const std::filesystem::path directory =
        std::filesystem::temp_directory_path() / "midi2spc-brr-root-test";
    std::filesystem::create_directories(directory);
    const std::filesystem::path file = directory / "Edited Bass-root42.brr";
    // Loop offset 9 (block 1), then two 9-byte blocks.
    const std::vector<char> bytes = {
        9, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0
    };
    {
        std::ofstream stream(file, std::ios::binary);
        stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }

    midi2spc::SampleBank bank;
    const std::optional<midi2spc::BrrSample> sample =
        bank.addmusicKSample(file.string());
    REQUIRE(sample.has_value());
    REQUIRE(sample->basePitch == 42);
    REQUIRE(sample->loopStartBlock == 1);
    REQUIRE(sample->bytes.size() == 18);
    REQUIRE(midi2spc::brrPitchWord(*sample, 42, 0.0, true) == 4096);
    REQUIRE_FALSE(
        bank.addmusicKSample((directory / "missing-root60.brr").string())
      .has_value()
    );
    std::filesystem::remove_all(directory);
}

TEST_CASE("External non-looping BRR accepts BRRPreview's loop sentinel",
          "[brr][exchange]") {
    const auto file = std::filesystem::temp_directory_path() / "midi2spc-sentinel-root60.brr";
    {
        std::ofstream stream(file, std::ios::binary);
        const std::array<char, 11> bytes = {
            static_cast<char>(0xff), static_cast<char>(0xff), 1, 0, 0, 0, 0, 0, 0, 0, 0
        };
        stream.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    }
    midi2spc::SampleBank bank;
    const auto sample = bank.addmusicKSample(file.string());
    REQUIRE(sample.has_value());
    REQUIRE(sample->loopStartBlock == 0);
    REQUIRE(sample->bytes.front() == 1);
    std::filesystem::remove(file);
}

TEST_CASE(
    "[brr][addmusick][matching]"
) {
    midi2spc::SampleBank bank;
    bank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    const std::optional<std::string> flute =
        bank.bestAddmusicKMatch(
            "Flute Lead",
            73,
            72
        );
    const std::optional<std::string> bass =
        bank.bestAddmusicKMatch(
            "Fretless Bass",
            35,
            40
        );
    const std::optional<std::string> guitar =
        bank.bestAddmusicKMatch(
            "Nylon Acoustic Guitar",
            24,
            60
        );
    REQUIRE(flute.has_value());
    REQUIRE(bass.has_value());
    REQUIRE(guitar.has_value());
    REQUIRE(flute->starts_with("Air/"));
    REQUIRE(bass->starts_with("Bass/"));
    REQUIRE(guitar->starts_with("Guitar/"));
}

TEST_CASE(
    "Drum auto-assignment distinguishes pedal and open hats",
    "[brr][addmusick][drums]"
) {
    midi2spc::SampleBank bank;
    bank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    const std::optional<std::string> pedal =
        bank.bestDrumSample(
            44,
            "Pedal Hi-Hat"
        );
    const std::optional<std::string> open =
        bank.bestDrumSample(
            46,
            "Open Hi-Hat"
        );
    REQUIRE(
        pedal ==
        std::optional<std::string>(
            "Drum Kit/Acoustic/Hat Pedal.brr"
        )
    );
    REQUIRE(
        open ==
        std::optional<std::string>(
            "Drum Kit/Acoustic/Hat Open 1.brr"
        )
    );
}

TEST_CASE(
    "AddmusicK tuning is fractional and octave samples remain switchable",
    "[brr][addmusick][pitch][octave]"
) {
    midi2spc::SampleBank bank;
    bank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);

    const std::optional<std::string> c3 =
        bank.octaveVariant(
            "Keys/Acoustic Piano C4.brr",
            48
        );
    const std::optional<std::string> c5 =
        bank.octaveVariant(
            "Keys/Acoustic Piano C4.brr",
            72
        );
    REQUIRE(c3 ==
            std::optional<std::string>(
                "Keys/Acoustic Piano C3.brr"
            ));
    REQUIRE(c5 ==
            std::optional<std::string>(
                "Keys/Acoustic Piano C5.brr"
            ));

    midi2spc::BrrSample sample;
    sample.basePitch = 60;
    sample.sampleRate = 32'000;
    sample.tuning = 8;
    sample.subtuning = 0;
    const int c4Pitch =
        midi2spc::brrPitchWord(
            sample,
            60
        );
    const int c5Pitch =
        midi2spc::brrPitchWord(
            sample,
            72
        );
    REQUIRE(c4Pitch >= 4'090);
    REQUIRE(c4Pitch <= 4'105);
    REQUIRE(c5Pitch >= 8'190);
    REQUIRE(c5Pitch <= 8'210);
    REQUIRE(c5Pitch < 0x3FFF);
}

TEST_CASE(
    "Percussion BRR uses fixed AddmusicK pitch and exact ADSR",
    "[brr][percussion][tuning]"
) {
    midi2spc::SampleBank bank;
    bank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    const std::optional<midi2spc::BrrSample>
        kick =
            bank.addmusicKSample(
                "Drum Kit/Acoustic/Kick Hand.brr"
            );
    const std::optional<midi2spc::BrrSample>
        gong =
            bank.addmusicKSample(
                "Drum Kit/World/Asian Gong 1.brr"
            );
    REQUIRE(kick.has_value());
    REQUIRE(gong.has_value());
    REQUIRE(kick->adsr1 == 0xFF);
    REQUIRE(kick->adsr2 == 0xE0);
    REQUIRE(
        midi2spc::brrPitchWord(
            *kick,
            36,
            0.0,
            true
        ) == 0x07A8
    );
    REQUIRE(gong->adsr1 == 0x8F);
    REQUIRE(gong->adsr2 == 0x6D);
    REQUIRE(
        midi2spc::brrPitchWord(
            *gong,
            47,
            0.0,
            true
        ) == 0x0400
    );
    REQUIRE(
        midi2spc::brrPitchWord(
            *kick,
            36,
            12.0,
            true
        ) == 0x0F50
    );
    REQUIRE(
        midi2spc::brrPitchWord(
            *kick,
            36,
            -12.0,
            true
        ) == 0x03D4
    );
}

TEST_CASE(
    "SPC percussion sequence emits fixed pitch and AddmusicK ADSR",
    "[spc][percussion][driver]"
) {
    midi2spc::SampleBank bank;
    bank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 240;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({
        0,
        "Drums",
        {}
    });
    score.allocations.push_back({
        0,
        0,
        0,
        0,
        120,
        36,
        100,
        0
    });
    score.allocations.front().isPercussion = true;
    score.allocations.front().bundledSamplePath =
        "Drum Kit/Acoustic/Kick Hand.brr";
    midi2spc::OptimizerConfig config;
    config.enableSequenceCompression = false;
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(
            config,
            std::move(bank)
        ).compile(score);
    REQUIRE(result.validSpcImage);
    // Play the image and read the S-DSP registers it leaves behind.
    SNES_SPC* emulator = spc_new();
    REQUIRE(emulator != nullptr);
    REQUIRE(spc_load_spc(
        emulator,
        result.data.data(),
        static_cast<long>(result.data.size())
    ) == nullptr);
    std::array<short, 2'048> samples{};
    REQUIRE(spc_play(
        emulator,
        static_cast<int>(samples.size()),
        samples.data()
    ) == nullptr);
    std::vector<unsigned char> state(
        static_cast<std::size_t>(spc_file_size)
    );
    spc_save_spc(emulator, state.data());
    spc_delete(emulator);

    constexpr std::size_t dspRegisters = 0x10100;
    REQUIRE(state[dspRegisters + 0x02] == 0xA8);
    REQUIRE(state[dspRegisters + 0x03] == 0x07);
    REQUIRE(state[dspRegisters + 0x05] == 0xFF);
    REQUIRE(state[dspRegisters + 0x06] == 0xE0);
}

TEST_CASE("Tracks assigned the same AddmusicK sample share SRCN storage",
          "[brr][addmusick][assignment]") {
    midi2spc::SampleBank bank;
    bank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);

    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 960;
    song.tempo_events.push_back({0, 120.0});
    song.tracks = {
        {0, "Piano Left", {{0, 480, 60, 100, 0}}},
        {1, "Piano Right", {{480, 480, 64, 90, 0}}}
    };

    midi2spc::OptimizerConfig config;
    config.enableSampleMerging = false;
    config.extractHardwareEcho = false;
    config.trackSampleAssignments[0] =
        "Air/Bassoon.brr";
    config.trackSampleAssignments[1] =
        "Air/Bassoon.brr";

    const midi2spc::CompilationResult result =
        midi2spc::Compiler(std::move(bank)).compile(
            song,
            config
        );

    REQUIRE(result.voiceAllocation.allocations.size() == 2);
    REQUIRE(result.spc.sampleCount == 1);
    REQUIRE(result.spc.aramBudget.sample_directory == 4);
    REQUIRE(result.spc.aramBudget.brr_sample_pool == 900);
    REQUIRE(result.spc.validSpcImage);
}

TEST_CASE(
    "Smart trim leaves bundled loops untouched",
    "[brr][addmusick][trim]"
) {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 960;
    song.tempo_events.push_back({0, 120.0});
    song.tracks = {{0, "Bassoon", {{0, 480, 60, 100, 0}, {480, 480, 64, 90, 0}}}};
    midi2spc::OptimizerConfig config;
    config.enableSampleMerging = false;
    config.extractHardwareEcho = false;
    config.trackSampleAssignments[0] = "Air/Bassoon.brr";

    config.smartSampleTrim = true;
    midi2spc::SampleBank trimmedBank;
    trimmedBank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    const midi2spc::CompilationResult trimmed =
        midi2spc::Compiler(std::move(trimmedBank)).compile(song, config);
    config.smartSampleTrim = false;
    midi2spc::SampleBank untrimmedBank;
    untrimmedBank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    const midi2spc::CompilationResult untrimmed =
        midi2spc::Compiler(std::move(untrimmedBank)).compile(song, config);

    REQUIRE(trimmed.spc.validSpcImage);
    REQUIRE(trimmed.spc.data == untrimmed.spc.data);
}

TEST_CASE(
    "A track rate cap lowers a bundled one-shot and analysis sizes it exactly",
    "[brr][addmusick][rate-cap]"
) {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 960;
    song.tempo_events.push_back({0, 120.0});
    song.tracks = {{0, "Shaker", {{0, 480, 60, 100, 0}}}};
    midi2spc::OptimizerConfig config;
    config.enableSampleMerging = false;
    config.extractHardwareEcho = false;
    config.trackSampleAssignments[0] = "Drum Kit/Percussion/Shaker 1.brr";

    midi2spc::SampleBank fullBank;
    fullBank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    const midi2spc::CompilationResult full =
        midi2spc::Compiler(std::move(fullBank)).compile(song, config);

    config.trackSampleRateCaps[0] = 16'000;
    midi2spc::SampleBank cappedBank;
    cappedBank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    const midi2spc::CompilationResult capped =
        midi2spc::Compiler(std::move(cappedBank)).compile(song, config);

    config.deferSampleEncoding = true;
    midi2spc::SampleBank analysisBank;
    analysisBank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    const midi2spc::CompilationResult analyzed =
        midi2spc::Compiler(std::move(analysisBank)).compile(song, config);

    REQUIRE(capped.spc.validSpcImage);
    REQUIRE(capped.spc.sampleSummaries.at(0).sampleRate == 16'000);
    REQUIRE(capped.spc.aramBudget.brr_sample_pool <
            full.spc.aramBudget.brr_sample_pool);
    REQUIRE(analyzed.spc.aramBudget.brr_sample_pool ==
            capped.spc.aramBudget.brr_sample_pool);
}

TEST_CASE(
    "Compiler applies track octave offsets and dynamic sample variants",
    "[compiler][octave][brr]"
) {
    midi2spc::SampleBank bank;
    bank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 960;
    song.tempo_events.push_back({0, 120.0});
    song.tracks.push_back({
        0,
        "Piano",
        {
            {0, 240, 60, 100, 0},
            {240, 240, 72, 100, 0}
        }
    });
    midi2spc::OptimizerConfig config;
    config.enableSampleMerging = false;
    config.extractHardwareEcho = false;
    config.trackSampleAssignments[0] =
        "Keys/Acoustic Piano C4.brr";
    config.trackOctaveOffsets[0] = -1;
    config.enableDynamicSampleOctaves = true;
    const midi2spc::CompilationResult result =
        midi2spc::Compiler(std::move(bank)).compile(
            song,
            config
        );
    REQUIRE(
        result.voiceAllocation
            .allocations.size() == 2
    );
    REQUIRE(
        result.voiceAllocation
            .allocations[0].pitch == 48
    );
    REQUIRE(
        result.voiceAllocation
            .allocations[1].pitch == 60
    );
    REQUIRE(result.spc.sampleCount == 2);
}

TEST_CASE(
    "Compiler auto-assigns bundled samples without changing notes",
    "[brr][addmusick][compiler]"
) {
    midi2spc::SampleBank bank;
    bank.loadAddmusicKPack(MIDI2SPC_SAMPLE_PACK);
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 240;
    song.tempo_events.push_back({0, 120.0});
    song.tracks.push_back({
        0,
        "Flute Lead",
        {{0, 240, 72, 100, 0}}
    });
    song.tracks[0].programs = {73};
    song.tracks[0].gm_instrument_name =
        "Flute";
    midi2spc::OptimizerConfig config;
    config.autoAssignBundledSamples = true;
    config.enableSampleMerging = false;
    config.extractHardwareEcho = false;
    const midi2spc::CompilationResult result =
        midi2spc::Compiler(std::move(bank)).compile(
            song,
            config
        );
    REQUIRE(
        result.voiceAllocation.allocations.size() ==
        1
    );
    REQUIRE(result.spc.sampleCount == 1);
    REQUIRE(
        result.voiceAllocation.allocations
            .front().bundledSamplePath.starts_with(
                "Air/"
            )
    );
    REQUIRE(result.spc.validSpcImage);
}

TEST_CASE("S-DSP noise changes only on its counter clock",
          "[sdsp][noise]") {
    constexpr int clock = 5;  // counter period 768 samples at 32 kHz
    const auto noise = midi2spc::sDspNoiseSamples(clock, 2000);
    REQUIRE(noise[767] == noise[0]);
    REQUIRE(noise[768] != noise[0]);
    REQUIRE(noise[1535] == noise[768]);
}

TEST_CASE("S-DSP noise LFSR has a 32767-step period", "[sdsp][noise]") {
    constexpr int everySample = 31;  // counter period 1
    const auto noise = midi2spc::sDspNoiseSamples(everySample, 32767 + 512);
    for (std::size_t index = 0; index < 512; ++index) {
        REQUIRE(noise[index] == noise[index + 32767]);
    }
}

TEST_CASE("Noise detector separates LFSR noise from a tone",
          "[sdsp][noise]") {
    const auto noise = midi2spc::sDspNoiseSamples(31, 8192);
    REQUIRE(midi2spc::looksLikeNoise(noise));

    std::vector<std::int16_t> tone(8192);
    for (std::size_t index = 0; index < tone.size(); ++index) {
        tone[index] = static_cast<std::int16_t>(
            8000.0 * std::sin(2.0 * std::numbers::pi * index / 100.0)
        );
    }
    REQUIRE_FALSE(midi2spc::looksLikeNoise(tone));
}

TEST_CASE("Simulated mix peak scales with the voice volume",
          "[sdsp][normalize]") {
    std::vector<std::int16_t> pcm(64);
    for (std::size_t index = 0; index < pcm.size(); ++index) {
        pcm[index] = static_cast<std::int16_t>(
            16000.0 * std::sin(2.0 * std::numbers::pi * index / 64.0)
        );
    }

    const auto peakAtVolume = [&pcm](int volume) {
        midi2spc::MixVoice voice;
        voice.pcm = &pcm;
        voice.loop = true;
        voice.loopEnd = pcm.size();
        voice.adsr1 = 0xFF;
        voice.adsr2 = 0xE0;
        voice.volumeLeft = volume;
        voice.volumeRight = volume;
        return midi2spc::simulateMixPeak({voice}, 0, 4000);
    };

    const double full = peakAtVolume(127);
    const double half = peakAtVolume(64);
    REQUIRE(full > 0.1);
    REQUIRE(half == Catch::Approx(full * 64.0 / 127.0).margin(0.005));
}
