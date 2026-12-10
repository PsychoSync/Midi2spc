#include "midi2spc/SpcCompiler.h"

#include "DspProbe.h"
#include "spc.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>

namespace {

midi2spc::AllocatedScore makeScore() {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 480;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({
        127,
        "Piano",
        {{0, 480, 60, 100, 0}}
    });

    midi2spc::AllocatedVoice voice;
    voice.channel = 0;
    voice.trackIndex = 0;
    voice.startTick = 0;
    voice.durationTicks = 480;
    voice.pitch = 60;
    voice.velocity = 100;
    voice.srcn = 0;
    score.allocations.push_back(voice);
    score.echoParameters.evolLeft = 24;
    score.echoParameters.evolRight = 24;
    score.echoParameters.efb = 32;
    score.echoParameters.edl = 1;
    score.echoParameters.fir = {127, 0, 0, 0, 0, 0, 0, 0};
    return score;
}

} // namespace

TEST_CASE("SpcCompiler writes a loadable 66048-byte SPC image",
          "[spc][compiler]") {
    midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler().compile(
            makeScore(),
            {"Test Song", "Midi2Spc", "Unit Test", "Catch2"}
        );

    REQUIRE(result.data.size() == 66'048);
    REQUIRE(std::memcmp(
        result.data.data(),
        "SNES-SPC700 Sound File Data v0.30",
        33
    ) == 0);
    REQUIRE(result.data[0x23] == 0x26);
    REQUIRE(result.data[0x24] == 30);
    REQUIRE(result.aramBudget.within_limit());
    REQUIRE(result.sampleCount == 1);

    SNES_SPC *emulator = spc_new();
    REQUIRE(emulator != nullptr);
    REQUIRE(spc_load_spc(
        emulator,
        result.data.data(),
        static_cast<long>(result.data.size())
    ) == nullptr);

    std::array<short, 128> samples{};
    REQUIRE(spc_play(
        emulator,
        static_cast<int>(samples.size()),
        samples.data()
    ) == nullptr);
    spc_delete(emulator);
}

TEST_CASE("SpcCompiler supports baked chord recipes",
          "[spc][samples][chord]") {
    midi2spc::AllocatedScore score = makeScore();
    score.recipes.push_back({
        60,
        {0, 4, 7},
        0,
        3
    });
    score.allocations.front().bakedSampleId = 0;

    midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler().compile(score);

    REQUIRE(result.sampleCount == 1);
    REQUIRE(result.aramBudget.brr_sample_pool > 0);
    REQUIRE(result.data.size() == 66'048);
}

TEST_CASE(
    "SPC remains audible after same-tick retrigger",
    "[spc][audio][retrigger]"
) {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 960;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({
        0,
        "Retrigger",
        {}
    });
    score.allocations.push_back({
        0,
        0,
        0,
        0,
        240,
        60,
        0,
        0
    });
    score.allocations.push_back({
        0,
        0,
        1,
        240,
        480,
        72,
        127,
        0
    });

    midi2spc::OptimizerConfig config;
    config.enableSequenceCompression = false;
    config.extractSubroutines = false;
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(result.validSpcImage);

    SNES_SPC* emulator = spc_new();
    REQUIRE(emulator != nullptr);
    REQUIRE(
        spc_load_spc(
            emulator,
            result.data.data(),
            static_cast<long>(result.data.size())
        ) == nullptr
    );
    constexpr int sampleRate = 32'000;
    constexpr int frames = sampleRate;
    std::array<short, frames * 2> samples{};
    REQUIRE(
        spc_play(
            emulator,
            static_cast<int>(samples.size()),
            samples.data()
        ) == nullptr
    );
    spc_delete(emulator);

    long double laterEnergy = 0.0;
    long double earlyEnergy = 0.0;
    const int laterStartFrame =
        static_cast<int>(
            0.35 * sampleRate
        );
    const int laterEndFrame =
        static_cast<int>(
            0.55 * sampleRate
        );
    int nonZero = 0;
    for (int frame = 0; frame < sampleRate / 5;
         ++frame) {
        const long long left =
            samples[frame * 2];
        const long long right =
            samples[frame * 2 + 1];
        earlyEnergy +=
            left * left + right * right;
    }
    for (int frame = laterStartFrame;
         frame < laterEndFrame;
         ++frame) {
        const long long left =
            samples[frame * 2];
        const long long right =
            samples[frame * 2 + 1];
        laterEnergy +=
            left * left + right * right;
        if (left != 0 || right != 0) {
            ++nonZero;
        }
    }
    CAPTURE(earlyEnergy, laterEnergy, nonZero);
    REQUIRE(nonZero > 100);
    REQUIRE(laterEnergy > 100);
}

TEST_CASE(
    "SPC keeps 64 consecutive retriggers audible",
    "[spc][audio][retrigger][sequence]"
) {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 64 * 240;
    score.song.tempo_events.push_back({
        0,
        120.0
    });
    score.song.tracks.push_back({
        0,
        "Repeated",
        {}
    });
    for (int index = 0; index < 64; ++index) {
        score.allocations.push_back({
            0,
            0,
            static_cast<std::size_t>(index),
            index * 240,
            240,
            60 + index % 12,
            96,
            0
        });
    }
    midi2spc::OptimizerConfig config;
    config.enableSequenceCompression = false;
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(result.validSpcImage);
    SNES_SPC* emulator = spc_new();
    REQUIRE(emulator != nullptr);
    REQUIRE(
        spc_load_spc(
            emulator,
            result.data.data(),
            static_cast<long>(result.data.size())
        ) == nullptr
    );
    constexpr int sampleRate = 32'000;
    constexpr int frames =
        static_cast<int>(17.0 * sampleRate);
    std::vector<short> samples(
        static_cast<std::size_t>(frames * 2)
    );
    REQUIRE(
        spc_play(
            emulator,
            static_cast<int>(samples.size()),
            samples.data()
        ) == nullptr
    );
    spc_delete(emulator);

    std::size_t audible = 0;
    for (int index = 0; index < 64; ++index) {
        const int start =
            static_cast<int>(
                (0.25 * index + 0.02) *
                sampleRate
            );
        const int end =
            start + sampleRate / 20;
        bool nonZero = false;
        for (int frame = start;
             frame < end;
             ++frame) {
            if (samples[frame * 2] != 0 ||
                samples[frame * 2 + 1] != 0) {
                nonZero = true;
                break;
            }
        }
        audible += nonZero ? 1 : 0;
    }
    REQUIRE(audible == 64);
}

TEST_CASE(
    "SPC reserves mix headroom for simultaneous full-level voices",
    "[spc][audio][mix][clipping]"
) {
    midi2spc::AllocatedScore score =
        makeScore();
    score.allocations.clear();
    for (int channel = 0; channel < 3;
         ++channel) {
        midi2spc::AllocatedVoice voice;
        voice.channel = channel;
        voice.trackIndex = 0;
        voice.startTick = 0;
        voice.durationTicks = 480;
        voice.pitch = 60;
        voice.velocity = 127;
        voice.srcn = 0;
        score.allocations.push_back(voice);
    }
    midi2spc::OptimizerConfig config;
    config.enableSequenceCompression = false;
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(result.validSpcImage);

    SNES_SPC* emulator = spc_new();
    REQUIRE(emulator != nullptr);
    REQUIRE(
        spc_load_spc(
            emulator,
            result.data.data(),
            static_cast<long>(result.data.size())
        ) == nullptr
    );
    constexpr int frames = 8'000;
    std::array<short, frames * 2> samples{};
    REQUIRE(
        spc_play(
            emulator,
            static_cast<int>(samples.size()),
            samples.data()
        ) == nullptr
    );
    spc_delete(emulator);

    std::size_t clippedSamples = 0;
    int peak = 0;
    for (const short sample : samples) {
        const int magnitude =
            std::abs(static_cast<int>(sample));
        peak = std::max(peak, magnitude);
        if (magnitude >= 32'760) {
            ++clippedSamples;
        }
    }
    CAPTURE(peak, clippedSamples);
    REQUIRE(peak > 1'000);
    REQUIRE(clippedSamples < 8);
}

TEST_CASE(
    "SPC image keeps the sample directory and driver off the stack page",
    "[spc][aram][layout]"
) {
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler().compile(makeScore());
    REQUIRE(result.validSpcImage);
    // The SPC700 stack lives in page 1 ($0100-$01FF). The sample directory
    // (DIR register) must not, and the driver must start above the directory.
    REQUIRE(result.data[0x10100 + 0x5D] == 0x02);
    const auto entry = static_cast<std::uint16_t>(
        result.data[0x25] |
        (result.data[0x26] << 8)
    );
    REQUIRE(entry >= 0x0200);
    REQUIRE(entry < 0x0600);
}

TEST_CASE(
    "Lossless sequence encoding costs about ten bytes per note",
    "[spc][sequence][size]"
) {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 24;
    score.song.duration_ticks = 1'000 * 24;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({0, "Dense Melody", {}});
    for (int index = 0; index < 1'000; ++index) {
        score.allocations.push_back({
            0,
            0,
            static_cast<std::size_t>(index),
            static_cast<std::int64_t>(index) * 24,
            20,
            48 + (index * 7) % 36,
            90 + (index * 11) % 30,
            0
        });
    }
    midi2spc::OptimizerConfig config;
    config.enableDynamicVoiceAllocation = true;
    config.extractSubroutines = true;
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(result.validSpcImage);
    REQUIRE(result.emittedNoteOnCount == 1'000);
    REQUIRE(result.sequenceBytes < 1'000 * 14);
}

TEST_CASE(
    "SPC note onsets stay on the MIDI clock through dense chords",
    "[spc][timing]"
) {
    // 200 slots, one every 48-56 ticks (50-58 ms at 120 BPM, 480 PPQ), each
    // with eight simultaneous notes on every channel. Work done between waits
    // must not accumulate as lateness, or the chords drift away from the grid.
    midi2spc::AllocatedScore score = makeScore();
    score.allocations.clear();
    constexpr int slotCount = 200;
    std::vector<int> expectedMs;
    std::int64_t tick = 0;
    for (int slot = 0; slot < slotCount; ++slot) {
        for (int channel = 0; channel < 8; ++channel) {
            midi2spc::AllocatedVoice voice;
            voice.channel = channel;
            voice.trackIndex = 0;
            voice.startTick = tick;
            voice.durationTicks = 24;
            voice.pitch = 48 + 2 * channel;
            voice.velocity = 100;
            voice.srcn = channel % 2;
            score.allocations.push_back(voice);
        }
        expectedMs.push_back(static_cast<int>(
            std::lround(static_cast<double>(tick) * 500.0 / 480.0)
        ));
        tick += 48 + 4 * ((slot * 7) % 3);
    }
    score.song.duration_ticks = tick + 48;

    midi2spc::OptimizerConfig config;
    config.enableSequenceCompression = false;
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(result.validSpcImage);

    const std::vector<midi2spc::test::DspEnvelopeProbe::Frame> frames =
        midi2spc::test::DspEnvelopeProbe::run(
            result.data,
            expectedMs.back() + 60
        );
    int worstLag = 0;
    for (const int start : expectedMs) {
        const int onset = midi2spc::test::DspEnvelopeProbe::attackAfter(
            frames,
            0,
            start - 10,
            start + 25
        );
        REQUIRE(onset >= 0);
        worstLag = std::max(worstLag, std::abs(onset - start));
    }
    // Probe steps are 1 ms and the timer can fire one tick early, so a few
    // milliseconds of error is expected; drift grows with every slot.
    CAPTURE(worstLag);
    REQUIRE(worstLag <= 4);
}

TEST_CASE("Driver's sample table loads each voice's SRCN",
          "[spc][driver][sample-table]") {
    // Two samples on two channels. Each voice must read its own row of the
    // sample table, so its SRCN register holds its sample's SRCN.
    midi2spc::AllocatedScore score = makeScore();
    score.allocations.clear();
    for (int channel = 0; channel < 2; ++channel) {
        midi2spc::AllocatedVoice voice;
        voice.channel = channel;
        voice.trackIndex = 0;
        voice.startTick = 0;
        voice.durationTicks = 480;
        voice.pitch = 60 + 7 * channel;
        voice.velocity = 100;
        voice.srcn = channel;
        score.allocations.push_back(voice);
    }
    midi2spc::OptimizerConfig config;
    config.enableSequenceCompression = false;
    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(score);
    REQUIRE(result.validSpcImage);

    SNES_SPC* emulator = spc_new();
    REQUIRE(emulator != nullptr);
    REQUIRE(spc_load_spc(
        emulator,
        result.data.data(),
        static_cast<long>(result.data.size())
    ) == nullptr);
    // 20 ms of 32 kHz stereo, 64 shorts per millisecond.
    std::vector<short> pcm(64 * 20);
    REQUIRE(spc_play(emulator, static_cast<int>(pcm.size()), pcm.data()) == nullptr);
    std::vector<std::uint8_t> state(66'048);
    spc_save_spc(emulator, state.data());
    spc_delete(emulator);

    constexpr std::size_t dspOffset = 0x10100;
    for (int channel = 0; channel < 2; ++channel) {
        const std::size_t voiceBase =
            dspOffset + static_cast<std::size_t>(channel) * 0x10;
        CAPTURE(channel);
        REQUIRE(state[voiceBase + 0x04] == channel);
    }
}
