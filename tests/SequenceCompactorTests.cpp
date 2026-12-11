#include "midi2spc/SpcCompiler.h"
#include "midi2spc/SequenceCompactor.h"
#include "spc.h"

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>

namespace {

midi2spc::AllocatedScore makeRepeatingScore() {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 16 * 4 * 480;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({
        0,
        "Repeating Piano",
        {}
    });

    const int pattern[] = {60, 64, 67, 72};
    for (int bar = 0; bar < 16; ++bar) {
        for (int beat = 0; beat < 4; ++beat) {
            midi2spc::AllocatedVoice voice;
            voice.channel =
                static_cast<int>(beat % 8);
            voice.trackIndex = 0;
            voice.originalNoteIndex =
                static_cast<std::size_t>(
                    bar * 4 + beat
                );
            voice.startTick =
                bar * 4 * 480 + beat * 480;
            voice.durationTicks = 360;
            voice.pitch = pattern[beat];
            voice.velocity = 96;
            voice.srcn = 0;
            score.allocations.push_back(voice);
        }
    }
    return score;
}

} // namespace

TEST_CASE("Sequence compression extracts a repeated 16-bar phrase",
          "[sequence][compression]") {
    midi2spc::OptimizerConfig config;
    config.enableSequenceCompression = true;
    config.targetPpq = 48;
    config.extractSubroutines = true;
    config.enableTransposedSubroutines = true;
    config.thinContinuousControllers = true;
    config.enableDynamicVoiceAllocation = false;

    midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(
            makeRepeatingScore()
        );

    REQUIRE(result.validSpcImage);
    REQUIRE(result.rawSequenceBytes >
            result.sequenceBytes);
    REQUIRE(result.sequenceSubroutines >= 1);
    REQUIRE(result.sequenceLoops >= 15);
    REQUIRE(
        result.sequenceBytes * 10 <=
        result.rawSequenceBytes * 3
    );

    SNES_SPC* emulator = spc_new();
    REQUIRE(emulator != nullptr);
    REQUIRE(spc_load_spc(
        emulator,
        result.data.data(),
        static_cast<long>(result.data.size())
    ) == nullptr);
    std::array<short, 4'096> samples{};
    REQUIRE(spc_play(
        emulator,
        static_cast<int>(samples.size()),
        samples.data()
    ) == nullptr);
    spc_delete(emulator);
}

TEST_CASE("Sequence compression can be disabled losslessly",
          "[sequence][compression][disabled]") {
    midi2spc::OptimizerConfig compressedConfig;
    compressedConfig.enableSequenceCompression = true;
    compressedConfig.extractSubroutines = true;

    midi2spc::OptimizerConfig rawConfig =
        compressedConfig;
    rawConfig.enableSequenceCompression = false;
    rawConfig.extractSubroutines = false;

    const midi2spc::SpcCompilationResult compressed =
        midi2spc::SpcCompiler(compressedConfig).compile(
            makeRepeatingScore()
        );
    const midi2spc::SpcCompilationResult raw =
        midi2spc::SpcCompiler(rawConfig).compile(
            makeRepeatingScore()
        );

    REQUIRE(compressed.validSpcImage);
    REQUIRE(raw.validSpcImage);
    REQUIRE(compressed.sequenceBytes <
            raw.sequenceBytes);
    REQUIRE(
        raw.sequenceBytes ==
        raw.rawSequenceBytes
    );
    REQUIRE(raw.sequenceSubroutines == 0);
    REQUIRE(raw.sequenceLoops == 0);
}

TEST_CASE("Transposed patterns reuse one pitch-patched subroutine",
          "[sequence][compression][transpose]") {
    midi2spc::AllocatedScore score;
    score.song.ticks_per_quarter_note = 480;
    score.song.duration_ticks = 16 * 4 * 480;
    score.song.tempo_events.push_back({0, 120.0});
    score.song.tracks.push_back({
        0,
        "Transposed Phrase",
        {}
    });
    for (int bar = 0; bar < 16; ++bar) {
        const int root =
            60 + (bar % 2) * 5;
        for (int beat = 0; beat < 4; ++beat) {
            score.allocations.push_back({
                0,
                0,
                static_cast<std::size_t>(
                    bar * 4 + beat
                ),
                bar * 4 * 480 + beat * 480,
                240,
                root + beat,
                96,
                0
            });
        }
    }

    midi2spc::OptimizerConfig config;
    config.enableSequenceCompression = true;
    config.targetPpq = 48;
    config.extractSubroutines = true;
    config.enableTransposedSubroutines = true;

    const midi2spc::SpcCompilationResult result =
        midi2spc::SpcCompiler(config).compile(score);
    // Raw notes now cost 3-5 bytes, so the 8 bytes of patches per transposed
    // note are a larger share of the fold than before.
    REQUIRE(result.sequenceSubroutines == 1);
    REQUIRE(result.sequenceBytes * 4 <=
            result.rawSequenceBytes * 3);
    REQUIRE(result.validSpcImage);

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
    spc_delete(emulator);
}

TEST_CASE("Sequence compactor thins repeated controller values per step",
          "[sequence][controllers][thin]") {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    std::vector<midi2spc::CompactSequenceEvent> events;
    for (int index = 0; index < 16; ++index) {
        midi2spc::CompactSequenceEvent event;
        event.tick = index * 4;
        event.channel = 0;
        event.op = midi2spc::CompactSequenceOp::Controller;
        event.controller = 7;
        event.value = 80 + (index % 2);
        events.push_back(event);
    }
    midi2spc::CompactSequenceEvent nextStep;
    nextStep.tick = 120;
    nextStep.channel = 0;
    nextStep.op =
        midi2spc::CompactSequenceOp::Controller;
    nextStep.controller = 7;
    nextStep.value = 96;
    events.push_back(nextStep);

    midi2spc::OptimizerConfig config;
    config.enableSequenceCompression = true;
    config.targetPpq = 48;
    config.extractSubroutines = false;
    config.thinContinuousControllers = true;
    config.enableDynamicVoiceAllocation = false;
    const midi2spc::SequenceCompactionResult result =
        midi2spc::SequenceCompactor(config).compact(
            song,
            events
        );

    std::size_t remaining = 0;
    for (const midi2spc::SequenceBar& bar :
         result.mainBars) {
        remaining += bar.events.size();
    }
    REQUIRE(remaining == 2);
    REQUIRE(result.rawBytes >
            result.compressedBytes);
}

TEST_CASE(
    "Dynamic sequence compression preserves source PPQ timing",
    "[sequence][fidelity][dynamic]"
) {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 960;
    song.tempo_events.push_back({0, 120.0});
    song.tracks.push_back({
        0,
        "Piano",
        {{37, 91, 60, 100, 0}}
    });
    midi2spc::CompactSequenceEvent event;
    event.tick = 37;
    event.durationTicks = 91;
    event.channel = 0;
    event.op = midi2spc::CompactSequenceOp::NoteOn;
    event.pitch = 60;
    event.velocity = 100;

    midi2spc::OptimizerConfig config;
    config.enableDynamicVoiceAllocation = true;
    config.enableSequenceCompression = true;
    config.targetPpq = 48;
    config.extractSubroutines = false;
    const midi2spc::SequenceCompactionResult result =
        midi2spc::SequenceCompactor(config).compact(
            song,
            {event}
        );
    REQUIRE(result.effectivePpq == 480);
    REQUIRE(!result.mainBars.empty());
    REQUIRE(result.mainBars.front().events.size() == 1);
    REQUIRE(
        result.mainBars.front().events.front().tick ==
        37
    );
    REQUIRE(
        result.mainBars.front()
            .events.front().durationTicks ==
        91
    );
}

TEST_CASE(
    "Same-tick retriggers key off before key on",
    "[sequence][fidelity][retrigger]"
) {
    midi2spc::SongIR song;
    song.ticks_per_quarter_note = 480;
    song.duration_ticks = 480;
    song.tempo_events.push_back({0, 120.0});
    midi2spc::CompactSequenceEvent noteOn;
    noteOn.tick = 240;
    noteOn.op = midi2spc::CompactSequenceOp::NoteOn;
    noteOn.channel = 0;
    noteOn.pitch = 72;
    noteOn.velocity = 127;
    midi2spc::CompactSequenceEvent noteOff = noteOn;
    noteOff.op = midi2spc::CompactSequenceOp::NoteOff;
    midi2spc::OptimizerConfig config;
    config.enableSequenceCompression = true;
    config.extractSubroutines = false;
    config.enableDynamicVoiceAllocation = true;
    const midi2spc::SequenceCompactionResult result =
        midi2spc::SequenceCompactor(config).compact(
            song,
            {noteOn, noteOff}
        );
    REQUIRE(!result.mainBars.empty());
    std::vector<midi2spc::CompactSequenceEvent> ordered;
    for (const midi2spc::SequenceBar& bar :
         result.mainBars) {
        ordered.insert(
            ordered.end(),
            bar.events.begin(),
            bar.events.end()
        );
    }
    REQUIRE(ordered.size() == 2);
    REQUIRE(
        ordered[0].op ==
        midi2spc::CompactSequenceOp::NoteOff
    );
    REQUIRE(
        ordered[1].op ==
        midi2spc::CompactSequenceOp::NoteOn
    );
}
