#include "midi2spc/BrrCodec.h"
#include "DspProbe.h"
#include "midi2spc/Compiler.h"
#include "midi2spc/SoundFontBank.h"
#include "midi2spc/SongSplitter.h"
#include "midi2spc/SoundFontCache.h"
#include "midi2spc/SpcCompiler.h"
#include "midi2spc/VoiceAllocator.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <numbers>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

void appendWord(
    std::vector<std::uint8_t>& bytes,
    std::uint16_t value
) {
    bytes.push_back(
        static_cast<std::uint8_t>(value & 0xFF)
    );
    bytes.push_back(
        static_cast<std::uint8_t>(value >> 8)
    );
}

void appendDword(
    std::vector<std::uint8_t>& bytes,
    std::uint32_t value
) {
    for (int shift = 0; shift < 32; shift += 8) {
        bytes.push_back(
            static_cast<std::uint8_t>(
                value >> shift
            )
        );
    }
}

void appendFourCC(
    std::vector<std::uint8_t>& bytes,
    const char* value
) {
    bytes.insert(
        bytes.end(),
        value,
        value + 4
    );
}

void appendFixedString(
    std::vector<std::uint8_t>& bytes,
    const std::string& value,
    std::size_t size
) {
    for (std::size_t index = 0;
         index < size;
         ++index) {
        bytes.push_back(
            static_cast<std::uint8_t>(
                index < value.size()
                    ? value[index]
                    : 0
            )
        );
    }
}

std::vector<std::uint8_t> chunk(
    const char* id,
    std::vector<std::uint8_t> payload
) {
    std::vector<std::uint8_t> result;
    appendFourCC(result, id);
    appendDword(
        result,
        static_cast<std::uint32_t>(
            payload.size()
        )
    );
    result.insert(
        result.end(),
        payload.begin(),
        payload.end()
    );
    if (payload.size() % 2 != 0) {
        result.push_back(0);
    }
    return result;
}

std::vector<std::uint8_t> listChunk(
    const char* type,
    const std::vector<std::vector<std::uint8_t>>&
        children
) {
    std::vector<std::uint8_t> payload;
    appendFourCC(payload, type);
    for (const auto& child : children) {
        payload.insert(
            payload.end(),
            child.begin(),
            child.end()
        );
    }
    return chunk("LIST", std::move(payload));
}

void appendGenerator(
    std::vector<std::uint8_t>& data,
    std::uint16_t generator,
    std::uint16_t amount
) {
    appendWord(data, generator);
    appendWord(data, amount);
}

std::filesystem::path createTinySoundFont(
    bool includeDrums = true,
    int melodicBank = 0,
    bool noisePcm = false,
    bool layeredZones = false,
    bool looping = false,
    bool decayingOneShot = false
) {
    std::filesystem::path path =
        std::filesystem::temp_directory_path() /
        ("midi2spc-generated-" +
         std::to_string(melodicBank) +
         "-" +
         (includeDrums ? "drums" : "melodic") +
         (noisePcm ? "-noise" : "") +
         (layeredZones ? "-layered" : "") +
         (looping ? "-looped" : "") +
         (decayingOneShot ? "-decaying" : "") +
         ".sf2");
    constexpr std::size_t frameCount = 4096;
    std::vector<std::uint8_t> sampleData;
    sampleData.reserve(frameCount * 2);
    std::uint32_t noiseState = 0x2545F491U;
    for (std::size_t frame = 0;
         frame < frameCount;
         ++frame) {
        if (noisePcm) {
            // xorshift32: white noise that does not repeat within the sample.
            noiseState ^= noiseState << 13;
            noiseState ^= noiseState >> 17;
            noiseState ^= noiseState << 5;
            appendWord(
                sampleData,
                static_cast<std::uint16_t>(noiseState >> 16)
            );
            continue;
        }
        const double phase =
            2.0 * std::numbers::pi *
            4.0 *
            static_cast<double>(frame) /
            frameCount;
        // The decaying one-shot is silent for its first 1024 frames, then
        // falls 60 dB by the last frame.
        constexpr std::size_t kDecayLeadFrames = 1'024;
        double gain = 1.0;
        if (decayingOneShot) {
            gain = frame < kDecayLeadFrames
                ? 0.0
                : std::pow(
                      10.0,
                      -3.0 *
                          static_cast<double>(frame - kDecayLeadFrames) /
                          static_cast<double>(frameCount - kDecayLeadFrames)
                  );
        }
        appendWord(
            sampleData,
            static_cast<std::uint16_t>(
                static_cast<std::int16_t>(
                    std::lround(
                        std::sin(phase) *
                        22'000.0 *
                        gain
                    )
                )
            )
        );
    }

    std::vector<std::uint8_t> info;
    appendFixedString(
        info,
        "midi2spc generated fixture",
        26
    );
    const auto infoList = listChunk(
        "INFO",
        {chunk("INAM", info)}
    );
    const auto sampleList = listChunk(
        "sdta",
        {chunk("smpl", sampleData)}
    );

    std::vector<std::uint8_t> presetHeaders;
    const auto appendPresetHeader =
        [&](const std::string& name,
            std::uint16_t preset,
            std::uint16_t bank,
            std::uint16_t bag) {
            appendFixedString(
                presetHeaders,
                name,
                20
            );
            appendWord(presetHeaders, preset);
            appendWord(presetHeaders, bank);
            appendWord(presetHeaders, bag);
            appendDword(presetHeaders, 0);
            appendDword(presetHeaders, 0);
            appendDword(presetHeaders, 0);
        };
    appendPresetHeader(
        "Generated Piano",
        0,
        static_cast<std::uint16_t>(
            melodicBank
        ),
        0
    );
    if (includeDrums) {
        appendPresetHeader(
            "Generated Drums",
            0,
            128,
            1
        );
    }
    appendPresetHeader(
        "EOP",
        0,
        0,
        includeDrums ? 2 : 1
    );

    std::vector<std::uint8_t> presetBags;
    for (int index = 0;
         index < (includeDrums ? 3 : 2);
         ++index) {
        appendWord(
            presetBags,
            static_cast<std::uint16_t>(
                index
            )
        );
        appendWord(presetBags, 0);
    }
    std::vector<std::uint8_t> presetGenerators;
    appendGenerator(
        presetGenerators,
        41,
        0
    );
    if (includeDrums) {
        appendGenerator(
            presetGenerators,
            41,
            0
        );
    }
    std::vector<std::uint8_t> presetModulators(10);

    std::vector<std::uint8_t> instruments;
    appendFixedString(
        instruments,
        "Generated Instrument",
        20
    );
    appendWord(instruments, 0);
    appendFixedString(
        instruments,
        "EOI",
        20
    );
    appendWord(
        instruments,
        noisePcm || layeredZones ? 2 : 1
    );

    // Plain fixtures have one zone. The noise fixture has two key zones: keys
    // 0-59 use the default (immediate) release, keys 60-127 a 2 s release, so
    // a note in the upper zone triggers the GAIN-mode Release op. The layered
    // fixture has two full-range zones, so every note plays both.
    std::vector<std::uint8_t> instrumentBags;
    std::vector<std::uint8_t> instrumentGenerators;
    if (layeredZones) {
        appendWord(instrumentBags, 0);
        appendWord(instrumentBags, 0);
        appendGenerator(instrumentGenerators, 53, 0);
        appendWord(instrumentBags, 1);
        appendWord(instrumentBags, 0);
        appendGenerator(instrumentGenerators, 53, 0);
        appendWord(instrumentBags, 2);
        appendWord(instrumentBags, 0);
    } else if (noisePcm) {
        appendWord(instrumentBags, 0);
        appendWord(instrumentBags, 0);
        appendGenerator(instrumentGenerators, 43, 0 | (59 << 8));
        appendGenerator(instrumentGenerators, 53, 0);
        appendWord(instrumentBags, 2);
        appendWord(instrumentBags, 0);
        appendGenerator(instrumentGenerators, 43, 60 | (127 << 8));
        appendGenerator(instrumentGenerators, 38, 1200);
        appendGenerator(instrumentGenerators, 53, 0);
        appendWord(instrumentBags, 5);
        appendWord(instrumentBags, 0);
    } else {
        appendWord(instrumentBags, 0);
        appendWord(instrumentBags, 0);
        // Loop mode 1 (loop continuously) makes tsf use the sample's loop
        // points; without it the sample plays once.
        if (looping) {
            appendGenerator(instrumentGenerators, 54, 1);
        }
        appendGenerator(instrumentGenerators, 53, 0);
        appendWord(instrumentBags, looping ? 2 : 1);
        appendWord(instrumentBags, 0);
    }
    std::vector<std::uint8_t> instrumentModulators(10);

    std::vector<std::uint8_t> sampleHeaders;
    appendFixedString(
        sampleHeaders,
        "Generated Sine",
        20
    );
    appendDword(sampleHeaders, 0);
    appendDword(
        sampleHeaders,
        static_cast<std::uint32_t>(
            frameCount
        )
    );
    appendDword(sampleHeaders, 0);
    appendDword(
        sampleHeaders,
        static_cast<std::uint32_t>(
            frameCount
        )
    );
    appendDword(sampleHeaders, 16'000);
    sampleHeaders.push_back(60);
    sampleHeaders.push_back(0);
    appendWord(sampleHeaders, 0);
    appendWord(sampleHeaders, 1);
    if (sampleHeaders.size() != 46) {
        throw std::runtime_error(
            "Generated SF2 sample header is invalid"
        );
    }
    appendFixedString(sampleHeaders, "EOS", 20);
    sampleHeaders.resize(46 * 2, 0);

    const auto pdta = listChunk(
        "pdta",
        {
            chunk("phdr", presetHeaders),
            chunk("pbag", presetBags),
            chunk("pmod", presetModulators),
            chunk("pgen", presetGenerators),
            chunk("inst", instruments),
            chunk("ibag", instrumentBags),
            chunk("imod", instrumentModulators),
            chunk("igen", instrumentGenerators),
            chunk("shdr", sampleHeaders)
        }
    );

    std::vector<std::uint8_t> riffPayload;
    appendFourCC(riffPayload, "sfbk");
    riffPayload.insert(
        riffPayload.end(),
        infoList.begin(),
        infoList.end()
    );
    riffPayload.insert(
        riffPayload.end(),
        sampleList.begin(),
        sampleList.end()
    );
    riffPayload.insert(
        riffPayload.end(),
        pdta.begin(),
        pdta.end()
    );
    std::vector<std::uint8_t> file;
    appendFourCC(file, "RIFF");
    appendDword(
        file,
        static_cast<std::uint32_t>(
            riffPayload.size()
        )
    );
    file.insert(
        file.end(),
        riffPayload.begin(),
        riffPayload.end()
    );
    std::ofstream stream(
        path,
        std::ios::binary
    );
    stream.write(
        reinterpret_cast<const char*>(file.data()),
        static_cast<std::streamsize>(file.size())
    );
    return path;
}

bool containsNonZero(
    const std::vector<std::int16_t>& samples
) {
    return std::any_of(
        samples.begin(),
        samples.end(),
        [](std::int16_t sample) {
            return sample != 0;
        }
    );
}

} // namespace

TEST_CASE(
    "TinySoundFont renders melodic and drum samples into valid BRR",
    "[soundfont][brr]"
) {
    const std::filesystem::path path =
        createTinySoundFont();
    midi2spc::SoundFontBank bank(path);
    REQUIRE(bank.presets().size() >= 2);
    REQUIRE(bank.hasPreset(0, 0));
    REQUIRE(bank.hasPreset(128, 0));

    const midi2spc::PcmSample piano =
        midi2spc::Sf2SampleExtractor::extract(
            bank,
            0,
            0,
            60,
            100,
            16'000,
            false
        );
    const midi2spc::PcmSample kick =
        midi2spc::Sf2SampleExtractor::extract(
            bank,
            128,
            0,
            36,
            120,
            22'050,
            true
        );
    REQUIRE(containsNonZero(piano.samples));
    REQUIRE(containsNonZero(kick.samples));
    REQUIRE(piano.samples.size() % 16 == 0);
    REQUIRE(kick.samples.size() % 16 == 0);

    const midi2spc::BrrSample encoded =
        midi2spc::BrrEncoder::encode(piano);
    REQUIRE(encoded.bytes.size() % 9 == 0);
    REQUIRE(
        encoded.loopStartBlock >= 0
    );
    REQUIRE(
        encoded.loopStartBlock <
            static_cast<int>(
                encoded.bytes.size() / 9
            )
    );
}

TEST_CASE(
    "TinySoundFont chord baking mixes notes without clipping",
    "[soundfont][chord]"
) {
    midi2spc::SoundFontBank bank(
        createTinySoundFont()
    );
    midi2spc::MergedSampleRecipe recipe;
    recipe.rootPitch = 60;
    recipe.intervalSemitones = {0, 4, 7};
    recipe.sourceProgram = 0;

    const midi2spc::PcmSample chord =
        midi2spc::Sf2SampleExtractor::bakeChord(
            bank,
            recipe,
            100,
            16'000
        );
    REQUIRE(containsNonZero(chord.samples));
    REQUIRE(std::all_of(
        chord.samples.begin(),
        chord.samples.end(),
        [](std::int16_t sample) {
            return sample > -32'768 &&
                   sample < 32'767;
        }
    ));
}

TEST_CASE(
    "SPC compilation uses configured SoundFont samples",
    "[soundfont][spc]"
) {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 480;
    score.song.tempo_events.push_back({
        0,
        120.0
    });
    score.song.tracks.push_back({
        0,
        "SoundFont Piano",
        {}
    });
    midi2spc::AllocatedVoice voice;
    voice.trackIndex = 0;
    voice.startTick = 0;
    voice.durationTicks = 240;
    voice.pitch = 60;
    voice.velocity = 100;
    voice.gmProgram = 0;
    score.allocations.push_back(voice);

    midi2spc::OptimizerConfig config;
    config.soundFontPath =
        createTinySoundFont().string();
    config.useSoundFontForSpc = true;
    config.soundFontMelodicSampleRate =
        16'000;
    config.enableSampleMerging = false;

    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(
            score
        );
    REQUIRE(result.validSpcImage);
    REQUIRE(result.sampleCount == 1);
    REQUIRE(result.aramBudget.brr_sample_pool > 0);
}

TEST_CASE(
    "SoundFont SPC generation is opt in",
    "[soundfont][config]"
) {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 480;
    score.song.tempo_events.push_back({
        0,
        120.0
    });
    score.song.tracks.push_back({
        0,
        "Fallback",
        {}
    });
    midi2spc::AllocatedVoice voice;
    voice.durationTicks = 240;
    voice.pitch = 60;
    voice.velocity = 100;
    score.allocations.push_back(voice);

    midi2spc::OptimizerConfig config;
    config.soundFontPath =
        "/definitely/not/a/soundfont.sf2";
    config.enableSampleMerging = false;
    config.useSoundFontForSpc = false;
    REQUIRE(
        midi2spc::SpcCompiler(config)
            .compile(score)
            .validSpcImage
    );

    config.useSoundFontForSpc = true;
    REQUIRE_THROWS(
        midi2spc::SpcCompiler(config)
            .compile(score)
    );
}

TEST_CASE(
    "Bundled GeneralUser percussion renders distinct GM hat notes",
    "[soundfont][percussion][generaluser]"
) {
    midi2spc::SoundFontBank bank(
        std::filesystem::path(__FILE__)
            .parent_path() /
        "../gui/Resources/SoundFonts/"
        "GeneralUser-GS.sf2"
    );
    REQUIRE(bank.hasPreset(128, 0));
    const midi2spc::PcmSample pedalHat =
        midi2spc::Sf2SampleExtractor::extract(
            bank,
            128,
            0,
            44,
            100,
            22'050,
            true
        );
    const midi2spc::PcmSample openHat =
        midi2spc::Sf2SampleExtractor::extract(
            bank,
            128,
            0,
            46,
            100,
            22'050,
            true
        );
    REQUIRE(containsNonZero(pedalHat.samples));
    REQUIRE(containsNonZero(openHat.samples));
    const std::size_t common =
        std::min(
            pedalHat.samples.size(),
            openHat.samples.size()
        );
    REQUIRE(common > 32);
    REQUIRE(
        !std::equal(
            pedalHat.samples.begin(),
            pedalHat.samples.begin() +
                static_cast<std::ptrdiff_t>(
                    common
                ),
            openHat.samples.begin()
        )
    );
}

TEST_CASE(
    "SoundFont preview falls back to original bank when percussion bank is absent",
    "[soundfont][percussion][fallback]"
) {
    const std::filesystem::path font =
        createTinySoundFont(false, 7);
    midi2spc::SoundFontBank bank(font);
    REQUIRE_FALSE(bank.hasPreset(128, 0));
    REQUIRE(bank.hasPreset(7, 0));

    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 480;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({
        0,
        "Bank Seven Custom Instrument",
        {}
    });
    midi2spc::AllocatedVoice voice;
    voice.startTick = 0;
    voice.durationTicks = 240;
    voice.pitch = 44;
    voice.velocity = 100;
    voice.gmProgram = 0;
    voice.gmBank = 7;
    voice.isPercussion = true;
    score.allocations.push_back(voice);
    midi2spc::OptimizerConfig config;
    config.soundFontPath = font.string();
    config.useSoundFontForSpc = true;
    config.enableSampleMerging = false;
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(
            score
        );
    REQUIRE(result.validSpcImage);
    REQUIRE(std::any_of(
        result.warnings.begin(),
        result.warnings.end(),
        [](const std::string& warning) {
            return warning.find(
                       "no percussion bank 128"
                   ) != std::string::npos;
        }
    ));
}

TEST_CASE(
    "SoundFont note regions follow the zone root key",
    "[soundfont][native]"
) {
    midi2spc::SoundFontBank bank(createTinySoundFont(false, 7));
    const std::vector<midi2spc::Sf2NoteRegion> low =
        bank.noteLayers(7, 0, 60, 100);
    const std::vector<midi2spc::Sf2NoteRegion> high =
        bank.noteLayers(7, 0, 72, 100);
    REQUIRE(low.size() == 1);
    REQUIRE(high.size() == 1);
    REQUIRE(high[0].playedKey == 72);
    REQUIRE(high[0].span.start == low[0].span.start);
    REQUIRE(high[0].playbackRatio / low[0].playbackRatio ==
            Catch::Approx(2.0).epsilon(1e-9));
}

TEST_CASE(
    "SoundFont voices on one zone share a single native BRR sample",
    "[soundfont][native]"
) {
    const std::filesystem::path font = createTinySoundFont(false, 7);
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 4'000;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({0, "Bank Seven Melody", {}});
    for (int key = 60; key < 66; ++key) {
        midi2spc::AllocatedVoice voice;
        voice.startTick = (key - 60) * 480;
        voice.durationTicks = 240;
        voice.pitch = key;
        voice.velocity = 100;
        voice.gmProgram = 0;
        voice.gmBank = 7;
        score.allocations.push_back(voice);
    }
    midi2spc::OptimizerConfig config;
    config.soundFontPath = font.string();
    config.useSoundFontForSpc = true;
    config.enableSampleMerging = false;
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(score);

    REQUIRE(result.validSpcImage);
    REQUIRE(result.sampleCount == 1);
    REQUIRE(result.sampleSummaries.size() == 1);
    REQUIRE(result.sampleSummaries[0].soundFontNative);
}

TEST_CASE("Song splitter supports equal, time, and bar boundaries",
          "[split]") {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 32'000;
    song.tempo_events.push_back({0, 120.0});
    midi2spc::OptimizerConfig config;
    config.splitPartCount = 4;

    const auto equal =
        midi2spc::SongSplitter::ranges(
            song,
            config
        );
    REQUIRE(equal.size() == 4);
    REQUIRE(equal.front().startTick == 0);
    REQUIRE(equal.back().endTick == 32'000);

    config.splitMode =
        midi2spc::SplitMode::TimeSeconds;
    config.splitPartLengthsSeconds =
        {2.5, 2.5};
    const auto timed =
        midi2spc::SongSplitter::ranges(
            song,
            config
        );
    REQUIRE(timed.size() == 4);
    REQUIRE(timed[0].endTick == 2'400);
    REQUIRE(timed[1].endTick == 4'800);

    config.splitMode =
        midi2spc::SplitMode::Bars;
    config.splitPartLengthsBars = {4, 4};
    const auto bars =
        midi2spc::SongSplitter::ranges(
            song,
            config
        );
    REQUIRE(bars.size() == 4);
    REQUIRE(bars[0].endBar == 4);
    REQUIRE(bars[0].endTick == 4 * 4 * 480);
}

TEST_CASE(
    "Merged chords bake from the recipe's own SoundFont bank",
    "[soundfont][chord][bank]"
) {
    midi2spc::SoundFontBank bank(
        createTinySoundFont(false, 7)
    );
    midi2spc::MergedSampleRecipe recipe;
    recipe.rootPitch = 60;
    recipe.intervalSemitones = {0, 4, 7};
    recipe.sourceProgram = 0;
    recipe.sourceBank = 0;

    REQUIRE_THROWS(
        midi2spc::Sf2SampleExtractor::bakeChord(
            bank,
            recipe,
            100,
            16'000
        )
    );

    recipe.sourceBank = 7;
    const midi2spc::PcmSample chord =
        midi2spc::Sf2SampleExtractor::bakeChord(
            bank,
            recipe,
            100,
            16'000
        );
    REQUIRE(containsNonZero(chord.samples));
}

TEST_CASE(
    "SoundFont extraction cache keys include render duration",
    "[soundfont][cache]"
) {
    midi2spc::SoundFontBank bank(
        createTinySoundFont()
    );
    const midi2spc::PcmSample tiny =
        midi2spc::Sf2SampleExtractor::extract(
            bank, 0, 0, 60, 100, 16'000, false, 1
        );
    const midi2spc::PcmSample full =
        midi2spc::Sf2SampleExtractor::extract(
            bank, 0, 0, 60, 100, 16'000, false, 900
        );
    REQUIRE(tiny.samples.size() <= 64);
    REQUIRE(full.samples.size() > 1'000);
}

TEST_CASE(
    "SoundFont file fingerprint changes when the file changes",
    "[soundfont][cache]"
) {
    const std::filesystem::path original =
        createTinySoundFont();
    const std::filesystem::path copy =
        std::filesystem::temp_directory_path() /
        "midi2spc-fingerprint-copy.sf2";
    std::filesystem::copy_file(
        original,
        copy,
        std::filesystem::copy_options::overwrite_existing
    );
    const std::uint64_t before =
        midi2spc::soundFontFileFingerprint(copy);

    {
        std::ofstream stream(
            copy,
            std::ios::binary | std::ios::app
        );
        stream << "edited";
    }
    REQUIRE(
        midi2spc::soundFontFileFingerprint(copy) !=
        before
    );
}

TEST_CASE(
    "Hardware noise hits keep sounding after another note's release",
    "[soundfont][spc][noise]"
) {
    // Channel 0 plays the noise hi-hat (key 48, immediate release). Channel 1
    // plays key 72, whose 2 s release is a GAIN-mode Release. Channel 1's next
    // note then reloads its voice, which rewrites the noise-enable register
    // from the shadow. Channel 0's next hit must still be noise.
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 480 * 2;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({0, "Hi-hat", {}});
    const auto addNote = [&score](
        int channel,
        std::int64_t startTick,
        int pitch
    ) {
        midi2spc::AllocatedVoice voice;
        voice.channel = channel;
        voice.trackIndex = 0;
        voice.startTick = startTick;
        voice.durationTicks = 48;
        voice.pitch = pitch;
        voice.velocity = 100;
        voice.gmProgram = 0;
        score.allocations.push_back(voice);
    };
    addNote(0, 0, 48);        // 0 ms
    addNote(1, 96, 72);       // 100 ms: Release on channel 1 at 150 ms
    addNote(0, 192, 48);      // 200 ms
    addNote(1, 240, 72);      // 250 ms: reloads channel 1
    addNote(0, 384, 48);      // 400 ms: must still be noise

    midi2spc::OptimizerConfig config;
    config.soundFontPath = createTinySoundFont(true, 0, true).string();
    config.useSoundFontForSpc = true;
    config.soundFontMelodicSampleRate = 16'000;
    config.enableSampleMerging = false;

    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(result.validSpcImage);
    REQUIRE(result.hardwareNoiseSampleCount == 1);

    const auto frames = midi2spc::test::DspEnvelopeProbe::run(
        result.data,
        500
    );
    for (const int start : {0, 200, 400}) {
        const int onset = midi2spc::test::DspEnvelopeProbe::attackAfter(
            frames,
            0,
            start - 10,
            start + 60
        );
        CAPTURE(start);
        REQUIRE(onset >= 0);
        // A voice whose noise bit is clear plays its silent placeholder, so
        // the envelope rises but nothing is heard.
        REQUIRE((frames[onset + 3].noiseEnable & 1) != 0);
    }
}

namespace {

midi2spc::Note layeredTestNote(std::int64_t startTick, std::int64_t durationTicks, int pitch) {
    midi2spc::Note note;
    note.start_tick = startTick;
    note.duration_ticks = durationTicks;
    note.pitch = pitch;
    note.velocity = 100;
    note.gm_program = 0;
    return note;
}

} // namespace

TEST_CASE(
    "A note takes one voice per SoundFont layer",
    "[soundfont][layers]"
) {
    const std::filesystem::path font = createTinySoundFont(false, 0, false, true);
    midi2spc::SongIR song;
    song.duration_ticks = 480;
    song.tracks.push_back({0, "Layered Piano", {}, 100});
    song.tracks[0].notes.push_back(layeredTestNote(0, 480, 60));

    midi2spc::OptimizerConfig config;
    config.soundFontPath = font.string();
    config.useSoundFontForSpc = true;
    const midi2spc::VoiceAllocationResult result =
        midi2spc::VoiceAllocator(
            config,
            midi2spc::cachedSoundFont(font.string())
        ).allocate(song);

    REQUIRE(result.inputNoteCount == 2);
    REQUIRE(result.allocations.size() == 2);
    REQUIRE(result.droppedNoteCount == 0);
    REQUIRE(result.allocations[0].layerIndex == 0);
    REQUIRE(result.allocations[1].layerIndex == 1);
    REQUIRE(result.allocations[0].channel != result.allocations[1].channel);

    config.playAllSoundFontLayers = false;
    const midi2spc::VoiceAllocationResult firstLayerOnly =
        midi2spc::VoiceAllocator(
            config,
            midi2spc::cachedSoundFont(font.string())
        ).allocate(song);
    REQUIRE(firstLayerOnly.allocations.size() == 1);
    REQUIRE(firstLayerOnly.allocations[0].layerIndex == 0);
}

TEST_CASE(
    "Layered voices steal and truncate like any other voice",
    "[soundfont][layers][allocation]"
) {
    const std::filesystem::path font = createTinySoundFont(false, 0, false, true);
    midi2spc::SongIR song;
    song.duration_ticks = 480;
    song.tracks.push_back({0, "Layered Chords", {}, 100});
    // Five simultaneous notes, two layers each: ten voices on eight channels.
    for (int pitch = 60; pitch < 65; ++pitch) {
        song.tracks[0].notes.push_back(layeredTestNote(0, 480, pitch));
    }

    midi2spc::OptimizerConfig config;
    config.soundFontPath = font.string();
    config.useSoundFontForSpc = true;
    const midi2spc::VoiceAllocationResult result =
        midi2spc::VoiceAllocator(
            config,
            midi2spc::cachedSoundFont(font.string())
        ).allocate(song);

    REQUIRE(result.inputNoteCount == 10);
    REQUIRE(result.allocations.size() == 10);
    REQUIRE(result.totalVoiceSteals == 2);
    REQUIRE(result.compactedPeakPolyphony == 8);
    REQUIRE(result.droppedNoteCount == 0);
}

TEST_CASE(
    "Both layers of a SoundFont note sound on the S-DSP",
    "[soundfont][layers][spc]"
) {
    const std::filesystem::path font = createTinySoundFont(false, 0, false, true);
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 480;
    song.tempo_events.push_back({0, 120.0});
    song.tracks.push_back({0, "Layered Piano", {}, 100});
    song.tracks[0].notes.push_back(layeredTestNote(0, 480, 60));

    midi2spc::OptimizerConfig config;
    config.soundFontPath = font.string();
    config.useSoundFontForSpc = true;
    config.soundFontMelodicSampleRate = 16'000;
    const midi2spc::VoiceAllocationResult allocation =
        midi2spc::VoiceAllocator(
            config,
            midi2spc::cachedSoundFont(font.string())
        ).allocate(song);

    midi2spc::AllocatedScore score;
    score.song = allocation.song;
    score.allocations = allocation.allocations;
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(result.validSpcImage);

    const auto frames = midi2spc::test::DspEnvelopeProbe::run(result.data, 100);
    for (const midi2spc::AllocatedVoice& voice : score.allocations) {
        CAPTURE(voice.layerIndex, voice.channel);
        REQUIRE(midi2spc::test::DspEnvelopeProbe::attackAfter(
            frames,
            voice.channel,
            0,
            50
        ) >= 0);
    }
}

TEST_CASE(
    "A bank the SoundFont lacks falls back to bank 0 with the same program",
    "[soundfont][preset]"
) {
    midi2spc::SoundFontBank bank(createTinySoundFont(false, 0));
    const std::optional<midi2spc::Sf2PresetChoice> choice =
        midi2spc::soundFontPresetForNote(bank, false, 21, 0);
    REQUIRE(choice.has_value());
    REQUIRE(choice->bank == 0);
    REQUIRE(choice->program == 0);
    REQUIRE_FALSE(
        midi2spc::soundFontPresetForNote(bank, false, 21, 22).has_value()
    );
}

TEST_CASE(
    "SPC export uses bundled samples for notes with no SoundFont preset",
    "[soundfont][spc][preset]"
) {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 480;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({0, "Missing Preset", {}});
    midi2spc::AllocatedVoice voice;
    voice.trackIndex = 0;
    voice.startTick = 0;
    voice.durationTicks = 240;
    voice.pitch = 60;
    voice.velocity = 100;
    voice.gmBank = 21;
    voice.gmProgram = 22;
    score.allocations.push_back(voice);

    midi2spc::OptimizerConfig config;
    config.soundFontPath = createTinySoundFont(false, 0).string();
    config.useSoundFontForSpc = true;
    config.enableSampleMerging = false;

    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(result.validSpcImage);
    REQUIRE(std::any_of(
        result.warnings.begin(),
        result.warnings.end(),
        [](const std::string& warning) {
            return warning.find("no preset for bank 21") !=
                   std::string::npos;
        }
    ));
}

TEST_CASE(
    "Cached SoundFont BRR compiles to the same SPC as a fresh encode",
    "[soundfont][cache]"
) {
    const std::filesystem::path font = createTinySoundFont(false, 0);
    const std::filesystem::path cacheRoot =
        std::filesystem::temp_directory_path() / "midi2spc-cache-test";
    std::filesystem::remove_all(cacheRoot);

    midi2spc::SoundFontConversionOptions options;
    options.melodicRateCap = 16'000;
    options.workers = 2;
    const midi2spc::SoundFontConversionSummary summary =
        midi2spc::convertSoundFont(
            midi2spc::SoundFontBank(font),
            cacheRoot,
            options
        );
    REQUIRE(summary.entries > 0);
    REQUIRE(summary.written == summary.entries);
    REQUIRE(summary.bytes > 0);

    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 960;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({0, "Cached Piano", {}});
    for (int pitch : {60, 64}) {
        midi2spc::AllocatedVoice voice;
        voice.trackIndex = 0;
        voice.startTick = pitch == 60 ? 0 : 480;
        voice.durationTicks = 240;
        voice.pitch = pitch;
        voice.velocity = 100;
        voice.gmProgram = 0;
        score.allocations.push_back(voice);
    }

    midi2spc::OptimizerConfig config;
    config.soundFontPath = font.string();
    config.useSoundFontForSpc = true;
    config.soundFontMelodicSampleRate = 16'000;
    config.enableSampleMerging = false;
    const midi2spc::SpcCompilationResult fresh =
        midi2spc::SpcCompiler(config).compile(score);

    config.soundFontCacheDirectory = cacheRoot.string();
    const midi2spc::SpcCompilationResult cached =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(fresh.validSpcImage);
    REQUIRE(cached.soundFontCacheHits > 0);
    REQUIRE(cached.data == fresh.data);
    std::filesystem::remove_all(cacheRoot);
}

namespace {

midi2spc::AllocatedScore singleOneShotNoteScore() {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 2'000;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({0, "One Shot", {}});
    midi2spc::AllocatedVoice voice;
    voice.trackIndex = 0;
    voice.startTick = 0;
    voice.durationTicks = 1'920;
    voice.pitch = 60;
    voice.velocity = 100;
    voice.gmProgram = 0;
    score.allocations.push_back(voice);
    return score;
}

} // namespace

TEST_CASE(
    "Smart trim is off by default and shortens a one-shot only when enabled",
    "[soundfont][trim]"
) {
    const std::filesystem::path font =
        createTinySoundFont(false, 0, false, false, false, true);
    const midi2spc::AllocatedScore score = singleOneShotNoteScore();

    midi2spc::OptimizerConfig config;
    config.soundFontPath = font.string();
    config.useSoundFontForSpc = true;
    config.enableSampleMerging = false;
    config.soundFontMelodicSampleRate = 16'000;

    const midi2spc::SpcCompilationResult whole =
        midi2spc::SpcCompiler(config).compile(score);
    // The conditioner's own silence floor drops the decay's last frames, so
    // the whole sample is slightly under 4096; the trimmer cuts far more.
    REQUIRE(whole.sampleSummaries[0].pcmFrames > 3'500);

    config.smartSampleTrim = true;
    config.smartSampleTrimLevel = midi2spc::SmartTrimLevel::Balanced;
    const midi2spc::SpcCompilationResult trimmed =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(trimmed.sampleSummaries[0].pcmFrames < 2'500);
}

TEST_CASE(
    "SoundFont cache entries are keyed by smart trim level",
    "[soundfont][cache][trim]"
) {
    const std::filesystem::path font =
        createTinySoundFont(false, 0, false, false, false, true);
    const std::filesystem::path cacheRoot =
        std::filesystem::temp_directory_path() / "midi2spc-trim-level-cache-test";
    std::filesystem::remove_all(cacheRoot);

    midi2spc::SoundFontConversionOptions options;
    options.melodicRateCap = 16'000;
    options.smartTrim = midi2spc::SmartTrimLevel::Balanced;
    const midi2spc::SoundFontConversionSummary summary =
        midi2spc::convertSoundFont(
            midi2spc::SoundFontBank(font),
            cacheRoot,
            options
        );
    REQUIRE(summary.written == summary.entries);

    const midi2spc::AllocatedScore score = singleOneShotNoteScore();
    midi2spc::OptimizerConfig config;
    config.soundFontPath = font.string();
    config.useSoundFontForSpc = true;
    config.enableSampleMerging = false;
    config.soundFontMelodicSampleRate = 16'000;
    config.soundFontCacheDirectory = cacheRoot.string();
    config.smartSampleTrim = true;
    config.smartSampleTrimLevel = midi2spc::SmartTrimLevel::Balanced;
    const midi2spc::SpcCompilationResult balanced =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(balanced.soundFontCacheHits == balanced.sampleCount);

    config.smartSampleTrimLevel = midi2spc::SmartTrimLevel::Aggressive;
    const midi2spc::SpcCompilationResult aggressive =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(aggressive.soundFontCacheHits == 0);
    std::filesystem::remove_all(cacheRoot);
}

TEST_CASE(
    "Deferred analysis sizes every SoundFont sample exactly as the export does",
    "[soundfont][analysis]"
) {
    const std::filesystem::path font =
        createTinySoundFont(true);
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 4'000;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({0, "Melody", {}});
    score.song.tracks.push_back({1, "Drums", {}});
    for (int index = 0; index < 6; ++index) {
        midi2spc::AllocatedVoice voice;
        voice.trackIndex = 0;
        voice.startTick = index * 480;
        voice.durationTicks = 120 + index * 60;
        voice.pitch = 60 + index * 3;
        voice.velocity = 100;
        voice.gmProgram = 0;
        score.allocations.push_back(voice);
    }
    for (const int note : {36, 38}) {
        midi2spc::AllocatedVoice voice;
        voice.trackIndex = 1;
        voice.startTick = note * 10;
        voice.durationTicks = 120;
        voice.pitch = note;
        voice.velocity = 110;
        voice.isPercussion = true;
        voice.gmBank = 128;
        score.allocations.push_back(voice);
    }

    midi2spc::OptimizerConfig config;
    config.soundFontPath = font.string();
    config.useSoundFontForSpc = true;
    config.enableSampleMerging = false;
    config.soundFontMelodicSampleRate = 16'000;
    const midi2spc::SpcCompilationResult exported =
        midi2spc::SpcCompiler(config).compile(score);
    config.deferSampleEncoding = true;
    const midi2spc::SpcCompilationResult analyzed =
        midi2spc::SpcCompiler(config).compile(score);

    REQUIRE(exported.validSpcImage);
    REQUIRE(analyzed.validSpcImage);
    REQUIRE(analyzed.data.empty());
    REQUIRE(analyzed.aramBudget.brr_sample_pool ==
            exported.aramBudget.brr_sample_pool);
    REQUIRE(analyzed.sampleSummaries.size() ==
            exported.sampleSummaries.size());
    for (std::size_t index = 0;
         index < exported.sampleSummaries.size();
         ++index) {
        REQUIRE(analyzed.sampleSummaries[index].brrBytes ==
                exported.sampleSummaries[index].brrBytes);
        REQUIRE(analyzed.sampleSummaries[index].sampleRate ==
                exported.sampleSummaries[index].sampleRate);
    }
    REQUIRE(analyzed.soundFontRows.size() ==
            exported.soundFontRows.size());
    for (std::size_t index = 0;
         index < exported.soundFontRows.size();
         ++index) {
        REQUIRE(analyzed.soundFontRows[index].sampleBytes ==
                exported.soundFontRows[index].sampleBytes);
    }
}

TEST_CASE(
    "SoundFont conversion stores samples, including cropped one-shots, for a later export",
    "[soundfont][cache]"
) {
    const std::filesystem::path font =
        createTinySoundFont(false, 0);
    const std::filesystem::path cacheRoot =
        std::filesystem::temp_directory_path() / "midi2spc-song-convert-test";
    std::filesystem::remove_all(cacheRoot);

    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 2'000;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({0, "Short Notes", {}});
    for (const int pitch : {60, 64}) {
        midi2spc::AllocatedVoice voice;
        voice.trackIndex = 0;
        voice.startTick = pitch == 60 ? 0 : 480;
        voice.durationTicks = 120;
        voice.pitch = pitch;
        voice.velocity = 100;
        voice.gmProgram = 0;
        score.allocations.push_back(voice);
    }

    midi2spc::OptimizerConfig config;
    config.soundFontPath = font.string();
    config.useSoundFontForSpc = true;
    config.enableSampleMerging = false;
    config.soundFontMelodicSampleRate = 16'000;
    config.soundFontCacheDirectory = cacheRoot.string();
    config.soundFontCacheWriteOnMiss = true;

    // An analysis sizes the samples without encoding them, so it stores
    // nothing.
    config.deferSampleEncoding = true;
    const midi2spc::SpcCompilationResult analysis =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(analysis.validSpcImage);
    REQUIRE(!std::filesystem::exists(cacheRoot));

    config.deferSampleEncoding = false;
    std::atomic<std::size_t> readyCount{0};
    std::atomic<std::size_t> cachedCount{0};
    std::atomic<std::size_t> storedBytes{0};
    midi2spc::SoundFontConversionHooks hooks;
    hooks.sampleReady = [&](std::size_t, bool fromCache, std::size_t bytes) {
        ++readyCount;
        cachedCount += fromCache ? 1 : 0;
        storedBytes += bytes;
    };
    config.soundFontConversionHooks = &hooks;
    const midi2spc::SpcCompilationResult converted =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(converted.validSpcImage);
    REQUIRE(readyCount.load() == converted.sampleCount);
    REQUIRE(cachedCount.load() == 0);
    REQUIRE(storedBytes.load() > 0);
    // The one-shot is cropped to its notes, so its entry is keyed by the
    // cropped length and the pool is smaller than the full sample.
    REQUIRE(converted.sampleSummaries[0].pcmFrames < 4'096);

    config.soundFontConversionHooks = nullptr;
    config.soundFontCacheWriteOnMiss = false;
    const midi2spc::SpcCompilationResult exported =
        midi2spc::SpcCompiler(config).compile(score);
    midi2spc::OptimizerConfig uncachedConfig = config;
    uncachedConfig.soundFontCacheDirectory.clear();
    const midi2spc::SpcCompilationResult fresh =
        midi2spc::SpcCompiler(uncachedConfig).compile(score);
    REQUIRE(exported.soundFontCacheHits == exported.sampleCount);
    REQUIRE(exported.data == fresh.data);
    REQUIRE(exported.soundFontRows.size() == 1);
    REQUIRE(exported.soundFontRows[0].cached);
    REQUIRE(!fresh.soundFontRows[0].cached);
    std::filesystem::remove_all(cacheRoot);
}

TEST_CASE(
    "A track rate cap lowers a SoundFont one-shot and analysis sizes it exactly",
    "[soundfont][rate-cap]"
) {
    const std::filesystem::path font = createTinySoundFont(false, 0);
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 960;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({0, "Capped Piano", {}});
    for (const int pitch : {60, 64}) {
        midi2spc::AllocatedVoice voice;
        voice.trackIndex = 0;
        voice.startTick = pitch == 60 ? 0 : 480;
        voice.durationTicks = 240;
        voice.pitch = pitch;
        voice.velocity = 100;
        voice.gmProgram = 0;
        score.allocations.push_back(voice);
    }

    midi2spc::OptimizerConfig config;
    config.soundFontPath = font.string();
    config.useSoundFontForSpc = true;
    config.enableSampleMerging = false;
    const midi2spc::SpcCompilationResult full =
        midi2spc::SpcCompiler(config).compile(score);

    config.trackSampleRateCaps[0] = 8'000;
    const midi2spc::SpcCompilationResult capped =
        midi2spc::SpcCompiler(config).compile(score);
    config.deferSampleEncoding = true;
    const midi2spc::SpcCompilationResult analyzed =
        midi2spc::SpcCompiler(config).compile(score);

    REQUIRE(full.sampleSummaries.at(0).sampleRate > 8'000);
    REQUIRE(capped.validSpcImage);
    REQUIRE(capped.sampleSummaries.at(0).sampleRate == 8'000);
    REQUIRE(capped.aramBudget.brr_sample_pool <
            full.aramBudget.brr_sample_pool);
    REQUIRE(analyzed.aramBudget.brr_sample_pool ==
            capped.aramBudget.brr_sample_pool);
}

TEST_CASE(
    "SoundFont rows report the preset, loop, and waveform of their longest sample",
    "[soundfont][analysis]"
) {
    const std::filesystem::path font =
        createTinySoundFont(true, 0, false, false, true);
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 2'000;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({0, "Looped Melody", {}});
    for (const int pitch : {60, 64}) {
        midi2spc::AllocatedVoice voice;
        voice.trackIndex = 0;
        voice.startTick = pitch == 60 ? 0 : 480;
        voice.durationTicks = 480;
        voice.pitch = pitch;
        voice.velocity = 100;
        voice.gmProgram = 0;
        score.allocations.push_back(voice);
    }
    midi2spc::AllocatedVoice drum;
    drum.trackIndex = 1;
    drum.startTick = 0;
    drum.durationTicks = 240;
    drum.pitch = 36;
    drum.velocity = 110;
    drum.isPercussion = true;
    drum.gmBank = 128;
    score.allocations.push_back(drum);

    midi2spc::OptimizerConfig config;
    config.soundFontPath = font.string();
    config.useSoundFontForSpc = true;
    config.enableSampleMerging = false;
    config.deferSampleEncoding = true;
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(score);

    REQUIRE(result.soundFontRows.size() == 2);
    const midi2spc::SoundFontRowInfo& melody = result.soundFontRows[0];
    REQUIRE(!melody.plan.drum);
    REQUIRE(melody.plan.trackIndex == 0);
    REQUIRE(melody.presetName == "Bank 0 · Program 0 · Generated Piano");
    REQUIRE(melody.plan.sampleGroups.size() == 1);
    REQUIRE(melody.loops);
    REQUIRE(melody.loopStart == 0);
    REQUIRE(melody.loopEnd > 0);
    REQUIRE(melody.loopEnd % 16 == 0);
    // The loop covers the whole sample, so its bytes are its frames' blocks.
    REQUIRE(melody.sampleBytes ==
            static_cast<std::size_t>(melody.loopEnd / 16 * 9));
    REQUIRE(melody.waveform.size() == 160);
    const float peak = *std::max_element(
        melody.waveform.begin(),
        melody.waveform.end()
    );
    REQUIRE(peak > 0.5f);
    REQUIRE(peak <= 1.0f);
    REQUIRE(std::all_of(
        melody.waveform.begin(),
        melody.waveform.end(),
        [](float value) { return value >= 0.0f && value <= 1.0f; }
    ));

    const midi2spc::SoundFontRowInfo& kit = result.soundFontRows[1];
    REQUIRE(kit.plan.drum);
    REQUIRE(kit.plan.midiNote == 36);
    REQUIRE(kit.presetName == "Percussion · Generated Drums");
    REQUIRE(!kit.cached);
}

namespace {

// The S-DSP pitch registers (VxPITCH) of the eight voices after `milliseconds`
// of playback, read from the emulator's DSP block as DspProbe does.
std::array<int, 8> dspPitchRegisters(
    const std::vector<std::uint8_t>& spcImage,
    int milliseconds
) {
    SNES_SPC* emulator = spc_new();
    REQUIRE(emulator != nullptr);
    REQUIRE(spc_load_spc(
        emulator,
        spcImage.data(),
        static_cast<long>(spcImage.size())
    ) == nullptr);
    spc_clear_echo(emulator);
    std::array<short, 64> pcm{};
    for (int millisecond = 0; millisecond < milliseconds; ++millisecond) {
        spc_play(emulator, static_cast<int>(pcm.size()), pcm.data());
    }
    std::vector<std::uint8_t> state(66'048);
    spc_save_spc(emulator, state.data());
    spc_delete(emulator);
    constexpr std::size_t dspOffset = 0x10100;
    std::array<int, 8> pitches{};
    for (std::size_t voice = 0; voice < pitches.size(); ++voice) {
        const std::size_t base = dspOffset + voice * 0x10;
        pitches[voice] = state[base + 2] | (state[base + 3] << 8);
    }
    return pitches;
}

} // namespace

TEST_CASE(
    "A drum octave offset shifts the S-DSP pitch of a SoundFont drum",
    "[soundfont][drums][pitch]"
) {
    const std::filesystem::path font = createTinySoundFont(true);
    const auto playedPitch = [&](int octaves) {
        midi2spc::AllocatedScore score;
        score.song.ticks_per_quarter_note = 480;
        score.song.duration_ticks = 960;
        score.song.tempo_events.push_back({0, 120.0});
        score.song.tracks.push_back({0, "Drums", {}, 100});
        midi2spc::AllocatedVoice voice;
        voice.trackIndex = 0;
        voice.channel = 0;
        voice.startTick = 0;
        voice.durationTicks = 480;
        voice.pitch = 36;
        voice.velocity = 100;
        voice.isPercussion = true;
        score.allocations.push_back(voice);

        midi2spc::OptimizerConfig config;
        config.soundFontPath = font.string();
        config.useSoundFontForSpc = true;
        config.drumOctaveOffsets[36] = octaves;
        const midi2spc::SpcCompilationResult result =
            midi2spc::SpcCompiler(config).compile(score);
        REQUIRE(result.validSpcImage);
        return dspPitchRegisters(result.data, 20)[0];
    };

    const int normal = playedPitch(0);
    const int octaveDown = playedPitch(-1);
    REQUIRE(normal > 0);
    // One octave halves the S-DSP pitch, up to the register's rounding.
    REQUIRE(std::abs(octaveDown - normal / 2.0) <= 1.0);
}

TEST_CASE(
    "A noise-only SoundFont row is never reported as cached",
    "[soundfont][cache]"
) {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 480;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({0, "Hats", {}, 100});
    midi2spc::AllocatedVoice voice;
    voice.trackIndex = 0;
    voice.channel = 0;
    voice.startTick = 0;
    voice.durationTicks = 480;
    voice.pitch = 60;
    voice.velocity = 100;
    voice.gmProgram = 0;
    score.allocations.push_back(voice);

    const std::filesystem::path cacheRoot =
        std::filesystem::temp_directory_path() /
        "midi2spc-noise-row-cache-test";
    std::filesystem::remove_all(cacheRoot);
    midi2spc::OptimizerConfig config;
    config.soundFontPath = createTinySoundFont(false, 0, true).string();
    config.useSoundFontForSpc = true;
    config.soundFontCacheDirectory = cacheRoot.string();

    const midi2spc::SpcCompilationResult cached =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(cached.validSpcImage);
    REQUIRE(cached.hardwareNoiseSampleCount == 1);
    REQUIRE(cached.soundFontRows.size() == 1);
    REQUIRE(!cached.soundFontRows[0].cached);

    config.soundFontCacheDirectory.clear();
    const midi2spc::SpcCompilationResult uncached =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(!uncached.soundFontRows[0].cached);
    std::filesystem::remove_all(cacheRoot);
}

TEST_CASE(
    "SoundFont notes play the pitch their zone asks for",
    "[soundfont][pitch]"
) {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 1'440;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({0, "Melody", {}, 100});
    int index = 0;
    for (const int pitch : {60, 66, 72}) {
        midi2spc::AllocatedVoice voice;
        voice.trackIndex = 0;
        voice.channel = 0;
        voice.startTick = 480 * index++;
        voice.durationTicks = 480;
        voice.pitch = pitch;
        voice.velocity = 100;
        voice.gmProgram = 0;
        score.allocations.push_back(voice);
    }

    midi2spc::OptimizerConfig config;
    config.soundFontPath = createTinySoundFont(false, 0).string();
    config.useSoundFontForSpc = true;
    config.soundFontMelodicSampleRate = 16'000;
    config.enableSampleMerging = false;
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(result.validSpcImage);

    std::size_t voices = 0;
    for (const midi2spc::SpcSampleSummary& sample : result.sampleSummaries) {
        voices += sample.soundFontVoices;
        if (sample.soundFontVoices > 0) {
            REQUIRE(sample.maxAbsCentsError < 1.0);
        }
    }
    REQUIRE(voices == 3);
}

namespace {

midi2spc::SongIR singleMelodicNoteSong(
    int gmProgram = -1
) {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 960;
    song.tempo_events.push_back({0, 120.0});
    midi2spc::Note note;
    note.start_tick = 0;
    note.duration_ticks = 480;
    note.pitch = 60;
    note.velocity = 100;
    note.channel = 0;
    note.gm_program = gmProgram;
    song.tracks.push_back({0, "Melody", {note}});
    return song;
}

midi2spc::CompilationResult compileSampleAssignment(
    const std::filesystem::path& font,
    const midi2spc::SongIR& song,
    const std::map<int, std::string>& trackAssignments
) {
    midi2spc::OptimizerConfig config;
    config.soundFontPath = font.string();
    config.useSoundFontForSpc = true;
    config.enableSampleMerging = false;
    config.trackSampleAssignments = trackAssignments;
    return midi2spc::Compiler(midi2spc::SampleBank{}).compile(song, config);
}

} // namespace

TEST_CASE(
    "SoundFont sample headers skip the EOS terminator and keep their names",
    "[soundfont][samples]"
) {
    const midi2spc::SoundFontBank bank(createTinySoundFont());
    REQUIRE(bank.sampleHeaders().size() == 1);
    CHECK(bank.sampleHeaders()[0].name == "Generated Sine");
    CHECK(bank.sampleHeaders()[0].sampleRate == 16'000);
    const std::vector<midi2spc::Sf2PresetSample> samples =
        bank.presetSamples(0, 0);
    REQUIRE(samples.size() == 1);
    CHECK(samples[0].sampleIndex == 0);
    CHECK(samples[0].rootKey == 60);
}

TEST_CASE(
    "Sample assignment paths parse the index and optional cents",
    "[soundfont][samples]"
) {
    const auto plain = midi2spc::parseSoundFontSamplePath("soundfont:3");
    REQUIRE(plain.has_value());
    CHECK(plain->sampleIndex == 3);
    CHECK(plain->cents == 0);
    const auto shifted =
        midi2spc::parseSoundFontSamplePath("soundfont:12:-50");
    REQUIRE(shifted.has_value());
    CHECK(shifted->sampleIndex == 12);
    CHECK(shifted->cents == -50);
    CHECK(midi2spc::isSoundFontSamplePath("soundfont:3"));
    CHECK_FALSE(midi2spc::isSoundFontSamplePath("Drum Kit/Kick.brr"));
    CHECK_FALSE(midi2spc::parseSoundFontSamplePath("soundfont:x").has_value());
    CHECK_FALSE(midi2spc::parseSoundFontSamplePath("soundfont:3:").has_value());
    CHECK_FALSE(
        midi2spc::parseSoundFontSamplePath("soundfont:3:1.5").has_value()
    );
}

TEST_CASE(
    "A SoundFont sample assignment shifts the played pitch by its cents",
    "[soundfont][samples][pitch]"
) {
    const std::filesystem::path font = createTinySoundFont();
    const midi2spc::SongIR song = singleMelodicNoteSong();
    const auto playedPitch = [&](const std::string& path) {
        const midi2spc::CompilationResult result = compileSampleAssignment(
            font,
            song,
            {{0, path}}
        );
        REQUIRE(result.spc.validSpcImage);
        return dspPitchRegisters(result.spc.data, 20)[0];
    };

    const int plain = playedPitch("soundfont:0");
    REQUIRE(plain > 0);
    // One octave doubles the register; 50 cents crosses a semitone boundary,
    // so the shift is split between the played key and the fine tuning.
    CHECK(std::abs(playedPitch("soundfont:0:1200") - 2.0 * plain) <= 2.0);
    CHECK(std::abs(playedPitch("soundfont:0:50") -
                   plain * std::pow(2.0, 50.0 / 1200.0)) <= 2.0);
}

TEST_CASE(
    "A drum sample assignment ignores the MIDI key and shifts only by cents",
    "[soundfont][samples][drums][pitch]"
) {
    const std::filesystem::path font = createTinySoundFont();
    const auto playedPitch = [&](int pitch, const std::string& path) {
        midi2spc::SongIR song;
        song.ticks_per_quarter_note = 480;
        song.duration_ticks = 960;
        song.tempo_events.push_back({0, 120.0});
        midi2spc::Note note;
        note.duration_ticks = 480;
        note.pitch = pitch;
        note.velocity = 100;
        note.channel = 9;
        note.is_percussion = true;
        song.tracks.push_back({0, "Drums", {note}, 100});
        song.tracks.back().isDrumTrack = true;
        midi2spc::OptimizerConfig config;
        config.soundFontPath = font.string();
        config.useSoundFontForSpc = true;
        config.enableSampleMerging = false;
        config.drumSampleAssignments[pitch] = path;
        const midi2spc::CompilationResult result =
            midi2spc::Compiler(midi2spc::SampleBank{}).compile(song, config);
        REQUIRE(result.spc.validSpcImage);
        return dspPitchRegisters(result.spc.data, 20)[0];
    };

    const int low = playedPitch(36, "soundfont:0");
    REQUIRE(low > 0);
    CHECK(playedPitch(84, "soundfont:0") == low);
    CHECK(std::abs(playedPitch(36, "soundfont:0:1200") - 2.0 * low) <= 2.0);
}

TEST_CASE(
    "Tracks assigned the same SoundFont sample share one BRR sample",
    "[soundfont][samples]"
) {
    midi2spc::SongIR song = singleMelodicNoteSong();
    midi2spc::Note second = song.tracks[0].notes[0];
    second.start_tick = 480;
    second.pitch = 48;
    second.channel = 1;
    song.tracks.push_back({1, "Bass", {second}});

    const midi2spc::CompilationResult result = compileSampleAssignment(
        createTinySoundFont(),
        song,
        {{0, "soundfont:0"}, {1, "soundfont:0"}}
    );
    REQUIRE(result.spc.validSpcImage);
    REQUIRE(result.spc.soundFontRows.size() == 2);
    for (const midi2spc::SoundFontRowInfo& row :
         result.spc.soundFontRows) {
        CHECK(row.sampleIndex == 0);
        CHECK(row.sampleName == "Generated Sine");
        CHECK(row.shiftCents == 0);
    }
    CHECK(result.spc.sampleCount == 1);
}

TEST_CASE(
    "Invalid sample assignments fall back to the automatic sample",
    "[soundfont][samples]"
) {
    const std::filesystem::path font = createTinySoundFont();
    const midi2spc::SongIR song = singleMelodicNoteSong();
    const midi2spc::CompilationResult automatic =
        compileSampleAssignment(font, song, {});
    const midi2spc::CompilationResult invalid =
        compileSampleAssignment(font, song, {{0, "soundfont:9"}});
    REQUIRE(invalid.spc.validSpcImage);
    REQUIRE(invalid.spc.soundFontRows.size() == 1);
    CHECK(invalid.spc.soundFontRows[0].sampleIndex == 0);
    CHECK(invalid.spc.soundFontRows[0].shiftCents == 0);
    CHECK(dspPitchRegisters(invalid.spc.data, 20) ==
          dspPitchRegisters(automatic.spc.data, 20));
}

TEST_CASE(
    "An assigned sample plays for a program the SoundFont has no preset for",
    "[soundfont][samples]"
) {
    const midi2spc::CompilationResult result = compileSampleAssignment(
        createTinySoundFont(),
        singleMelodicNoteSong(40),
        {{0, "soundfont:0:0"}}
    );
    REQUIRE(result.spc.validSpcImage);
    REQUIRE(result.spc.soundFontRows.size() == 1);
    CHECK(result.spc.soundFontRows[0].sampleIndex == 0);
    CHECK(result.spc.soundFontRows[0].sampleName == "Generated Sine");
}

TEST_CASE(
    "SoundFont sample fundamentals come from the PCM, and noise is unpitched",
    "[soundfont][samples][pitch]"
) {
    const midi2spc::SoundFontBank tone(createTinySoundFont());
    const std::optional<double> hz = tone.sampleFundamentalHz(0);
    REQUIRE(hz.has_value());
    // The fixture is four cycles of a sine in 4096 frames at 16 kHz.
    CHECK(*hz == Catch::Approx(15.625).epsilon(0.03));

    const midi2spc::SoundFontBank noise(createTinySoundFont(false, 0, true));
    CHECK_FALSE(noise.sampleFundamentalHz(0).has_value());
}
