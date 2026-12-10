#include "midi2spc/BrrCodec.h"
#include "midi2spc/Compiler.h"
#include "midi2spc/ProceduralSynth.h"
#include "midi2spc/SongIR.h"
#include "midi2spc/SpcCompiler.h"

#include "spc.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <utility>
#include <vector>

namespace {

// Decodes `loops` repetitions of a looping BRR cycle from a cleared state.
std::vector<int> decodeLoops(
    const std::vector<std::uint8_t>& bytes,
    int loops,
    bool& overflowed
) {
    std::vector<int> output;
    int old = 0;
    int older = 0;
    overflowed = false;
    for (int loop = 0; loop < loops; ++loop) {
        for (std::size_t block = 0; block < bytes.size(); block += 9) {
            const int header = bytes[block];
            const int shift = header >> 4;
            const int filter = (header >> 2) & 3;
            for (std::size_t byte = 1; byte < 9; ++byte) {
                for (const int nibble : {
                         static_cast<int>(bytes[block + byte] >> 4),
                         static_cast<int>(bytes[block + byte] & 0x0F)}) {
                    const int signedNibble =
                        nibble >= 8 ? nibble - 16 : nibble;
                    bool sampleOverflow = false;
                    const int sample = midi2spc::sDspDecodeNibble(
                        signedNibble,
                        shift,
                        filter,
                        old,
                        older,
                        sampleOverflow
                    );
                    overflowed = overflowed || sampleOverflow;
                    output.push_back(sample);
                    older = old;
                    old = sample;
                }
            }
        }
    }
    return output;
}

} // namespace

TEST_CASE("Procedural waves use the S-DSP BRR block layout",
          "[procedural][brr]") {
    for (const midi2spc::ProceduralWave& wave :
         midi2spc::proceduralWaves()) {
        CAPTURE(wave.id);
        const std::vector<std::uint8_t> bytes =
            midi2spc::encodeProceduralBrr(
                midi2spc::synthesizeProceduralWave(wave),
                wave.f0Reset
            );
        const std::size_t blocks = bytes.size() / 9;
        REQUIRE(bytes.size() == 9 * (wave.cycleLength / 16));
        for (std::size_t block = 0; block < blocks; ++block) {
            const std::uint8_t header = bytes[block * 9];
            CAPTURE(block);
            REQUIRE((header >> 4) <= 12);
            const bool last = block + 1 == blocks;
            REQUIRE((header & 0x03) == (last ? 0x03 : 0x02));
        }
    }
}

TEST_CASE("Procedural waves decode without overflow and loop exactly",
          "[procedural][brr]") {
    for (const midi2spc::ProceduralWave& wave :
         midi2spc::proceduralWaves()) {
        CAPTURE(wave.id);
        const std::vector<std::uint8_t> bytes =
            midi2spc::encodeProceduralBrr(
                midi2spc::synthesizeProceduralWave(wave),
                wave.f0Reset
            );
        bool overflowed = false;
        const std::vector<int> output = decodeLoops(bytes, 8, overflowed);
        const auto cycle = static_cast<std::size_t>(wave.cycleLength);
        REQUIRE_FALSE(overflowed);
        for (std::size_t i = 0; i < cycle; ++i) {
            REQUIRE(output[3 * cycle + i] == output[7 * cycle + i]);
        }
    }
}

TEST_CASE("calcVxPitch matches the spec's reference values",
          "[procedural][pitch]") {
    REQUIRE(midi2spc::calcVxPitch(69, 32, 0) == 0x070A);
    REQUIRE(midi2spc::calcVxPitch(69, 64, -1) == 0x070A);
    REQUIRE(midi2spc::calcVxPitch(127, 64, 0) <= 0x3FFF);
}

TEST_CASE("Procedural samples play each note at calcVxPitch",
          "[procedural][pitch]") {
    // The BRR sample's sample rate and root must reproduce the spec's
    // pitch for every note, including the octave clamp at the top of range.
    for (const midi2spc::ProceduralProgram& program :
         midi2spc::proceduralPrograms()) {
        const midi2spc::ProceduralWave* wave =
            midi2spc::findProceduralWave(program.wave);
        REQUIRE(wave != nullptr);
        const midi2spc::BrrSample brr =
            midi2spc::proceduralBrrSample(program);
        for (int note = 0; note <= 127; ++note) {
            CAPTURE(program.name, note);
            const int expected = midi2spc::calcVxPitch(
                note,
                wave->cycleLength,
                wave->octaveOffset
            );
            const int actual = midi2spc::brrPitchWord(brr, note);
            REQUIRE(std::abs(actual - expected) <= 1);
        }
    }
}

namespace {

struct EmulatedRun {
    // S-DSP registers ($00-$7F) after each millisecond.
    std::vector<std::array<std::uint8_t, 0x80>> registers;
    // Largest absolute output sample.
    int peak = 0;
};

EmulatedRun runSpcImage(const std::vector<std::uint8_t>& image, int milliseconds) {
    SNES_SPC* emulator = spc_new();
    REQUIRE(emulator != nullptr);
    REQUIRE(spc_load_spc(
        emulator,
        image.data(),
        static_cast<long>(image.size())
    ) == nullptr);
    EmulatedRun run;
    std::array<short, 64> pcm{};
    std::vector<std::uint8_t> state(66'048);
    for (int millisecond = 0; millisecond < milliseconds; ++millisecond) {
        REQUIRE(spc_play(emulator, static_cast<int>(pcm.size()), pcm.data()) == nullptr);
        for (const short sample : pcm) {
            run.peak = std::max(run.peak, std::abs(static_cast<int>(sample)));
        }
        spc_save_spc(emulator, state.data());
        std::array<std::uint8_t, 0x80> registers{};
        std::copy_n(state.begin() + 0x10100, registers.size(), registers.begin());
        run.registers.push_back(registers);
    }
    spc_delete(emulator);
    return run;
}

// A score with one procedural voice per entry: channel index, GM program,
// and duration in ticks (480 ticks = 500 ms at 120 BPM).
midi2spc::AllocatedScore proceduralScore(
    const std::vector<std::pair<int, std::int64_t>>& channelsAndDurations,
    const std::vector<int>& gmPrograms
) {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 2'000;
    score.song.tempo_events.push_back({0, 120.0});
    for (std::size_t index = 0; index < gmPrograms.size(); ++index) {
        midi2spc::AllocatedVoice voice;
        voice.channel = channelsAndDurations[index].first;
        voice.startTick = 0;
        voice.durationTicks = channelsAndDurations[index].second;
        voice.pitch = 69;
        voice.velocity = 100;
        voice.gmProgram = gmPrograms[index];
        voice.bundledSamplePath =
            midi2spc::proceduralSamplePath(gmPrograms[index]);
        score.allocations.push_back(voice);
    }
    return score;
}

int voiceRegister(const EmulatedRun& run, int millisecond, int channel, int offset) {
    return run.registers[static_cast<std::size_t>(millisecond)]
        [static_cast<std::size_t>(channel * 0x10 + offset)];
}

int voicePitch(const EmulatedRun& run, int millisecond, int channel) {
    return voiceRegister(run, millisecond, channel, 0x02) |
           ((voiceRegister(run, millisecond, channel, 0x03) & 0x3F) << 8);
}

midi2spc::OptimizerConfig deterministicConfig() {
    midi2spc::OptimizerConfig config;
    config.enableSequenceCompression = false;
    return config;
}

} // namespace

TEST_CASE("Procedural programs with one wave share one BRR copy",
          "[procedural][sample]") {
    // W_BELL is the wave of GM 88, 93, 96 and 98: 18 bytes once, not four times.
    const midi2spc::AllocatedScore score = proceduralScore(
        {{0, 480}, {1, 480}, {2, 480}, {3, 480}},
        {88, 93, 96, 98}
    );
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(deterministicConfig()).compile(score);
    REQUIRE(result.validSpcImage);
    REQUIRE(result.aramBudget.brr_sample_pool == 18);
}

TEST_CASE("Procedural vibrato modulates only the vibrato programs",
          "[procedural][driver]") {
    // GM 16 (vibrato) and GM 17 (none) use the 32-sample wave an octave down.
    const midi2spc::AllocatedScore score = proceduralScore(
        {{0, 960}, {1, 960}},
        {16, 17}
    );
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(deterministicConfig()).compile(score);
    REQUIRE(result.validSpcImage);
    const EmulatedRun run = runSpcImage(result.data, 400);
    REQUIRE(run.peak > 1'000);

    int vibratoMin = 0x3FFF;
    int vibratoMax = 0;
    int steadyMin = 0x3FFF;
    int steadyMax = 0;
    for (int millisecond = 50; millisecond < 400; ++millisecond) {
        vibratoMin = std::min(vibratoMin, voicePitch(run, millisecond, 0));
        vibratoMax = std::max(vibratoMax, voicePitch(run, millisecond, 0));
        steadyMin = std::min(steadyMin, voicePitch(run, millisecond, 1));
        steadyMax = std::max(steadyMax, voicePitch(run, millisecond, 1));
    }
    const int base = midi2spc::calcVxPitch(69, 32, -1);
    CAPTURE(vibratoMin, vibratoMax, base);
    // The swing is centred on the base pitch and stays within about +/-1.6%.
    REQUIRE(vibratoMax - vibratoMin >= 8);
    REQUIRE(vibratoMax - vibratoMin <= base / 25);
    REQUIRE(std::abs((vibratoMin + vibratoMax) / 2 - base) <= base / 100);
    REQUIRE(steadyMin == steadyMax);
    REQUIRE(std::abs(steadyMin - base) <= 1);
}

TEST_CASE("Procedural echo programs add an echo buffer and set their EON bit",
          "[procedural][driver]") {
    // The song has no echo, so a flagged program brings in a 1-unit buffer
    // that only its voice feeds.
    const midi2spc::AllocatedScore score = proceduralScore(
        {{0, 480}, {1, 480}},
        {19, 17}
    );
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(deterministicConfig()).compile(score);
    REQUIRE(result.validSpcImage);
    REQUIRE(result.aramBudget.echo_buffer == 2'048);
    const EmulatedRun run = runSpcImage(result.data, 30);
    const std::array<std::uint8_t, 0x80>& registers = run.registers.back();
    CAPTURE(static_cast<int>(registers[0x4D]));
    REQUIRE((registers[0x4D] & 0x01) != 0);
    REQUIRE((registers[0x4D] & 0x02) == 0);
}

TEST_CASE("Procedural soft release switches the voice to GAIN decay",
          "[procedural][driver]") {
    // GM 19 releases with GAIN 0xB0 instead of key-off: ADSR is off afterwards
    // and the voice's GAIN holds the release rate.
    const midi2spc::AllocatedScore score = proceduralScore({{0, 192}}, {19});
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(deterministicConfig()).compile(score);
    REQUIRE(result.validSpcImage);
    const EmulatedRun run = runSpcImage(result.data, 320);
    const auto adsr1 = [&](int millisecond) {
        return voiceRegister(run, millisecond, 0, 0x05);
    };
    const auto gain = [&](int millisecond) {
        return voiceRegister(run, millisecond, 0, 0x07);
    };
    REQUIRE((adsr1(100) & 0x80) != 0);
    REQUIRE(gain(300) == 0xB0);
    REQUIRE((adsr1(300) & 0x80) == 0);
}

TEST_CASE("Procedural fallback substitutes only when ARAM does not fit",
          "[procedural][compiler]") {
    // GM 81 (sawtooth) is a SoundFont program. Substitution replaces its
    // native sample with the 18-byte procedural cycle; the fallback leaves it
    // alone because a one-note song fits ARAM.
    midi2spc::Note note;
    note.start_tick = 0;
    note.duration_ticks = 480;
    note.pitch = 69;
    note.velocity = 100;
    note.channel = 0;
    note.gm_program = 81;
    midi2spc::Track track;
    track.index = 0;
    track.name = "Lead";
    track.notes.push_back(note);
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 960;
    song.tempo_events.push_back({0, 120.0});
    song.tracks.push_back(track);

    const std::filesystem::path font =
        std::filesystem::path(__FILE__).parent_path() /
        "../gui/Resources/SoundFonts/GeneralUser-GS.sf2";
    midi2spc::OptimizerConfig config;
    config.useSoundFontForSpc = true;
    config.soundFontPath = font.string();
    config.enableSequenceCompression = false;

    SECTION("substitution uses the procedural sample") {
        config.proceduralSubstitution = true;
        const midi2spc::CompilationResult result =
            midi2spc::Compiler().compile(song, config);
        REQUIRE(result.spc.validSpcImage);
        REQUIRE(result.spc.sampleSummaries.size() == 1);
        REQUIRE_FALSE(result.spc.sampleSummaries[0].soundFontNative);
        REQUIRE(result.spc.sampleSummaries[0].brrBytes == 18);
    }

    SECTION("the fallback keeps the SoundFont sample when ARAM fits") {
        config.proceduralFallback = true;
        const midi2spc::CompilationResult result =
            midi2spc::Compiler().compile(song, config);
        REQUIRE(result.spc.validSpcImage);
        REQUIRE_FALSE(result.exceedsAramBudget);
        REQUIRE_FALSE(result.spc.sampleSummaries.empty());
        REQUIRE(result.spc.sampleSummaries[0].soundFontNative);
    }
}
