#include "midi2spc/BrrCodec.h"
#include "midi2spc/Compiler.h"
#include "midi2spc/EmbeddedSample.h"
#include "midi2spc/IrLowering.h"
#include "midi2spc/PerVoiceSpcEncoder.h"
#include "midi2spc/PreviewSegments.h"
#include "midi2spc/SongSplitter.h"
#include "midi2spc/SpcCompiler.h"
#include "midi2spc/SpcSequenceEncoder.h"
#include "midi2spc/TrackerEchoDetector.h"
#include "midi2spc/SequenceCompactor.h"
#include "midi2spc/TrackerCompile.h"
#include "midi2spc/TrackerLoader.h"
#include "midi2spc/TrackerSamplePipeline.h"
#include "midi2spc/TrackerUnroller.h"
#include "midi2spc/VoiceAllocator.h"

#include "DspProbe.h"
#include "spc.h"

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <set>
#include <string>
#include <vector>

namespace {

using midi2spc::AramBudget;
using midi2spc::CompactSequenceEvent;
using midi2spc::CompactSequenceOp;
using midi2spc::OptimizerConfig;
using midi2spc::SequenceBar;
using midi2spc::SequenceCompactionResult;
using midi2spc::SequenceCompactor;
using midi2spc::SequenceSubroutine;
using midi2spc::Note;
using midi2spc::SongIR;
using midi2spc::Track;
using midi2spc::kTrackerStereoController;
using midi2spc::tracker::Cell;
using midi2spc::tracker::Pattern;
using midi2spc::tracker::TrackerModule;
namespace ir = midi2spc::ir;

constexpr double kPi = 3.14159265358979323846;
constexpr std::size_t kSpcSize = 66'048;
constexpr std::size_t kAramSize = 65'536;
constexpr std::size_t kAramStart = 0x100;
constexpr int kSampleRate = 32'000;

// A module with one instrument on one looping sine sample (or a one-shot).
TrackerModule makeModule(
    ir::SourceFormat format,
    int channels,
    std::vector<Pattern> patterns,
    std::vector<int> orders,
    bool oneShot = false
) {
    TrackerModule module;
    module.format = format;
    module.formatName = "test";
    module.channelCount = channels;
    module.initialSpeed = 6;
    module.volumeBase = 64;
    module.linearFrequencies = format == ir::SourceFormat::Xm;
    module.orders = std::move(orders);
    module.patterns = std::move(patterns);

    module.song.format = format;
    module.song.ticksPerQuarter = ir::kTrackerTicksPerQuarter;
    module.song.tempo.push_back(midi2spc::TempoEvent{0, 125.0});
    for (int c = 0; c < channels; ++c) {
        ir::Channel channel;
        channel.name = "Ch " + std::to_string(c + 1);
        module.song.channels.push_back(channel);
    }

    ir::Instrument instrument;
    instrument.globalVolume = 64;
    instrument.keymap.assign(121, ir::KeyMapEntry{});
    ir::SubInstrument sub;
    sub.sampleIndex = 0;
    sub.defaultVolume = 64;
    instrument.subs.push_back(sub);
    module.song.instruments.push_back(instrument);

    ir::Sample sample;
    sample.pcm.resize(512);
    for (std::size_t frame = 0; frame < sample.pcm.size(); ++frame) {
        sample.pcm[frame] = static_cast<std::int16_t>(
            8000.0 * std::sin(2.0 * kPi * static_cast<double>(frame) / 64.0)
        );
    }
    sample.c5Speed = 8363.0;
    sample.isOneShot = oneShot;
    if (!oneShot) {
        sample.loop = ir::LoopMode::Forward;
        sample.loopStart = 0;
        sample.loopEnd = 512;
    }
    module.song.samples.push_back(sample);
    return module;
}

Pattern makePattern(int rows, int channels) {
    Pattern pattern;
    pattern.rows = rows;
    pattern.cells.assign(static_cast<std::size_t>(rows) * channels, Cell{});
    return pattern;
}

Cell& cellAt(Pattern& pattern, int channels, int row, int channel) {
    return pattern.cells[static_cast<std::size_t>(row) * channels + channel];
}

// A note (MIDI key + 1 in libxmp's code) on instrument 1.
Cell noteCell(int midiKey = 60) {
    Cell cell;
    cell.note = static_cast<std::uint8_t>(midiKey + 1);
    cell.instrument = 1;
    return cell;
}

// Unrolls, plans and lowers a module, optionally with echo detection, the way
// loadTrackerAsSongIR does for a file.
SongIR songFromModule(TrackerModule module, bool detectEcho = false) {
    midi2spc::tracker::TrackerEchoDetection echo;
    midi2spc::tracker::UnrollOptions options;
    if (detectEcho) {
        echo = midi2spc::tracker::detectTrackerEchoChannels(module);
        options.echoSendChannels = echo.sendChannels;
    }
    const midi2spc::tracker::UnrolledTracker unrolled =
        midi2spc::tracker::unrollTracker(module, options);
    const midi2spc::tracker::TrackerSamplePlan plan =
        midi2spc::tracker::buildTrackerSamplePlan(module, unrolled.usage);
    SongIR song = ir::toSongIR(unrolled.song, plan);
    song.echo_hint = echo.hint;
    return song;
}

void requireValidSpc(const std::vector<std::uint8_t>& spc) {
    REQUIRE(spc.size() == kSpcSize);
    const std::string header(spc.begin(), spc.begin() + 27);
    REQUIRE(header == "SNES-SPC700 Sound File Data");
}

// Counts Release sequence operations (the channel family for Release, with a
// GAIN exponential-decrease code) in ARAM.
int countReleaseOps(const std::vector<std::uint8_t>& spc) {
    constexpr std::uint8_t kReleaseFamily =
        midi2spc::SpcOp::family(midi2spc::SpcOp::Kind::Release, 0) & 0xF8;
    int count = 0;
    for (std::size_t index = kAramStart;
         index + 2 < spc.size() && index < kAramStart + kAramSize;
         ++index) {
        const std::uint8_t op = spc[index];
        const std::uint8_t gain = spc[index + 1];
        if ((op & 0xF8) == kReleaseFamily && gain >= 0xA1 && gain <= 0xBF) {
            ++count;
        }
    }
    return count;
}

// Mean square of interleaved stereo samples in [start, end) of `pcm`.
double meanSquare(const std::vector<short>& pcm, std::size_t start, std::size_t end) {
    double total = 0.0;
    for (std::size_t index = start; index < end; ++index) {
        total += static_cast<double>(pcm[index]) * pcm[index];
    }
    return end > start ? total / static_cast<double>(end - start) : 0.0;
}

// Milliseconds to interleaved sample index (stereo, 32 kHz).
std::size_t msToIndex(double milliseconds) {
    return static_cast<std::size_t>(milliseconds * kSampleRate / 1000.0) * 2;
}

} // namespace

TEST_CASE("Tracker modules compile to valid SPC images", "[tracker][endtoend]") {
    struct Case {
        ir::SourceFormat format;
        const char* name;
    };
    const Case cases[] = {
        {ir::SourceFormat::Mod, "MOD"},
        {ir::SourceFormat::Xm, "XM"},
        {ir::SourceFormat::It, "IT"},
    };
    for (const Case& test : cases) {
        INFO(test.name);
        Pattern pattern = makePattern(8, 2);
        cellAt(pattern, 2, 0, 0) = noteCell(60);
        cellAt(pattern, 2, 2, 1) = noteCell(67);
        cellAt(pattern, 2, 4, 0) = noteCell(64);
        const SongIR song = songFromModule(
            makeModule(test.format, 2, {pattern}, {0})
        );

        const midi2spc::CompilationResult result =
            midi2spc::Compiler().compile(song, midi2spc::OptimizerConfig{});

        REQUIRE(result.canExportSpc);
        REQUIRE(result.spc.aramBudget.used() <= kAramSize);
        requireValidSpc(result.spc.data);
        CHECK(result.spc.emittedNoteOnCount >= 3);
    }
}

TEST_CASE("Tracker songs with more than 16 channels compile", "[tracker][endtoend]") {
    constexpr int channels = 20;
    Pattern pattern = makePattern(4, channels);
    for (int channel = 0; channel < channels; ++channel) {
        cellAt(pattern, channels, 0, channel) = noteCell(48 + channel);
    }
    const SongIR song = songFromModule(
        makeModule(ir::SourceFormat::It, channels, {pattern}, {0})
    );

    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(song, midi2spc::OptimizerConfig{});

    REQUIRE(result.canExportSpc);
    requireValidSpc(result.spc.data);
}

TEST_CASE("NNA tail is stolen before a foreground note", "[tracker][voices]") {
    SongIR song;
    song.source_format = ir::SourceFormat::Mod;
    song.ticks_per_quarter_note = ir::kTrackerTicksPerQuarter;
    song.tempo_events.push_back(midi2spc::TempoEvent{0, 125.0});
    song.duration_ticks = 1000;
    // Seven foreground notes and one NNA tail fill the eight S-DSP voices. The
    // tail has the highest pitch, so pitch priority would keep it.
    for (int track = 0; track < 9; ++track) {
        midi2spc::Track lane;
        lane.index = track;
        midi2spc::Note note;
        note.start_tick = track == 8 ? 100 : 0;
        note.duration_ticks = track == 8 ? 500 : 1000;
        note.pitch = track == 7 ? 84 : (track == 8 ? 40 : 60 + track);
        note.velocity = 100;
        note.channel = 0;
        note.is_nna_tail = track == 7;
        lane.notes.push_back(note);
        song.tracks.push_back(lane);
    }

    const midi2spc::VoiceAllocationResult result =
        midi2spc::VoiceAllocator(midi2spc::OptimizerConfig{}).allocate(song);

    REQUIRE(result.stealEvents.size() == 1);
    CHECK(result.stealEvents.front().stolenTrackIndex == 7);
}

TEST_CASE("One-shot attack survives a steal against looped pads", "[tracker][voices]") {
    const auto build = [](std::int64_t incomingStart) {
        SongIR song;
        song.source_format = ir::SourceFormat::Xm;
        song.ticks_per_quarter_note = ir::kTrackerTicksPerQuarter;
        song.tempo_events.push_back(midi2spc::TempoEvent{0, 125.0});
        song.duration_ticks = 1000;
        for (int track = 0; track < 9; ++track) {
            midi2spc::Track lane;
            lane.index = track;
            midi2spc::Note note;
            note.velocity = 100;
            note.channel = 0;
            if (track < 7) {
                // Looped pads, sustained across the whole window.
                note.start_tick = 0;
                note.duration_ticks = 1000;
                note.pitch = 60 + track;
            } else if (track == 7) {
                // A one-shot percussion hit with the lowest pitch: pitch
                // priority alone would steal it first.
                note.start_tick = 0;
                note.duration_ticks = 300;
                note.pitch = 36;
                note.is_one_shot = true;
            } else {
                note.start_tick = incomingStart;
                note.duration_ticks = 500;
                note.pitch = 70;
            }
            lane.notes.push_back(note);
            song.tracks.push_back(lane);
        }
        return song;
    };

    // Two ticks is 40 ms at 125 BPM, inside the 60 ms attack: the pad is stolen.
    const auto inAttack = midi2spc::VoiceAllocator(midi2spc::OptimizerConfig{})
                              .allocate(build(2));
    REQUIRE(inAttack.stealEvents.size() == 1);
    CHECK(inAttack.stealEvents.front().stolenTrackIndex != 7);

    // Ten ticks is 200 ms: the attack is over and the hit can be stolen.
    const auto afterAttack = midi2spc::VoiceAllocator(midi2spc::OptimizerConfig{})
                                 .allocate(build(10));
    REQUIRE(afterAttack.stealEvents.size() == 1);
    CHECK(afterAttack.stealEvents.front().stolenTrackIndex == 7);
}

TEST_CASE("A release gain drives the S-DSP release", "[tracker][endtoend]") {
    const auto compileWithFade = [](int fadeout) {
        Pattern pattern = makePattern(4, 1);
        cellAt(pattern, 1, 0, 0) = noteCell(60);
        cellAt(pattern, 1, 2, 0).note = 0x81;   // key-off
        TrackerModule module = makeModule(ir::SourceFormat::It, 1, {pattern}, {0});
        module.song.instruments[0].fadeout = fadeout;
        const SongIR song = songFromModule(module);
        const midi2spc::CompilationResult result =
            midi2spc::Compiler().compile(song, midi2spc::OptimizerConfig{});
        REQUIRE(result.canExportSpc);
        return result.spc.data;
    };

    const std::vector<std::uint8_t> faded = compileWithFade(4096);
    const std::vector<std::uint8_t> plain = compileWithFade(0);

    CHECK(countReleaseOps(faded) > countReleaseOps(plain));
    CHECK(countReleaseOps(faded) >= 1);
}

TEST_CASE("Controller events attach to the note that covers them", "[tracker][controllers]") {
    std::vector<midi2spc::AllocatedVoice> voices(2);
    voices[0].trackIndex = 0;
    voices[0].channel = 2;
    voices[0].startTick = 0;
    voices[0].durationTicks = 100;
    voices[1].trackIndex = 0;
    voices[1].channel = 5;
    voices[1].startTick = 100;
    voices[1].durationTicks = 100;

    // Past the first note's midpoint: the first note covers it. Nearest start
    // would pick the second note here.
    const auto midpoint = midi2spc::trackerControllerAllocation(voices, 0, 60);
    REQUIRE(midpoint.has_value());
    CHECK(*midpoint == 0);

    // Exactly at the boundary: the second note starts and covers the tick.
    const auto boundary = midi2spc::trackerControllerAllocation(voices, 0, 100);
    REQUIRE(boundary.has_value());
    CHECK(*boundary == 1);

    // After both notes end, the latest note that started is the one that
    // takes it.
    const auto afterEnd = midi2spc::trackerControllerAllocation(voices, 0, 250);
    REQUIRE(afterEnd.has_value());
    CHECK(*afterEnd == 1);

    // A track with no voice yet gets nothing.
    CHECK_FALSE(midi2spc::trackerControllerAllocation(voices, 3, 60).has_value());
}

TEST_CASE("Echo detector folds a delayed quieter copy and keeps a countermelody", "[tracker][echo]") {
    Pattern pattern = makePattern(20, 3);
    // Channel 0 plays a melody every other row.
    for (int row = 0; row < 16; row += 2) {
        cellAt(pattern, 3, row, 0) = noteCell(60 + (row / 2) % 4);
    }
    // Channel 1 repeats it two rows later at about half the volume.
    for (int row = 0; row < 16; row += 2) {
        Cell echo = noteCell(60 + (row / 2) % 4);
        echo.volume = 33;                       // volume 32 of 64
        cellAt(pattern, 3, row + 2, 1) = echo;
    }
    // Channel 2 is an unrelated countermelody on other keys.
    for (int row = 1; row < 16; row += 2) {
        cellAt(pattern, 3, row, 2) = noteCell(72 + row % 3);
    }
    TrackerModule module = makeModule(ir::SourceFormat::Mod, 3, {pattern}, {0});

    const midi2spc::tracker::TrackerEchoDetection detection =
        midi2spc::tracker::detectTrackerEchoChannels(module);

    REQUIRE(detection.hint.active);
    REQUIRE(detection.hint.links.size() == 1);
    CHECK(detection.hint.links.front().sourceChannel == 0);
    CHECK(detection.hint.links.front().echoChannel == 1);
    CHECK(detection.hint.links.front().lagRows == 2);
    CHECK(detection.sendChannels == std::set<int>{0});
    CHECK(detection.echoChannels == std::set<int>{1});
    CHECK(detection.hint.edl >= 1);
    // The echo channel's notes are gone; the countermelody's remain.
    for (int row = 0; row < 20; ++row) {
        CHECK(module.patterns[0].cells[static_cast<std::size_t>(row) * 3 + 1].note == 0);
    }
    int countermelody = 0;
    for (int row = 0; row < 20; ++row) {
        countermelody += module.patterns[0].cells[static_cast<std::size_t>(row) * 3 + 2].note != 0;
    }
    CHECK(countermelody == 8);
}

TEST_CASE("Echo consolidation compiles with the S-DSP echo enabled", "[tracker][endtoend][echo]") {
    Pattern pattern = makePattern(20, 2);
    for (int row = 0; row < 16; row += 2) {
        cellAt(pattern, 2, row, 0) = noteCell(60 + (row / 2) % 4);
        Cell echo = noteCell(60 + (row / 2) % 4);
        echo.volume = 33;
        cellAt(pattern, 2, row + 2, 1) = echo;
    }
    const SongIR song = songFromModule(
        makeModule(ir::SourceFormat::It, 2, {pattern}, {0}),
        true
    );

    CHECK(song.echo_hint.active);
    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(song, midi2spc::OptimizerConfig{});

    REQUIRE(result.canExportSpc);
    CHECK(result.echo.parameters.edl >= 1);
    requireValidSpc(result.spc.data);
}

TEST_CASE("A detected loop repeats in the S-DSP sequence", "[tracker][endtoend][loop]") {
    // Pattern 0 plays two notes; pattern 1 plays one note and jumps back to
    // its own start on its last row. The loop starts at pattern 1: 16 rows in.
    Pattern first = makePattern(16, 1);
    cellAt(first, 1, 0, 0) = noteCell(60);
    cellAt(first, 1, 8, 0) = noteCell(67);
    Pattern second = makePattern(16, 1);
    cellAt(second, 1, 0, 0) = noteCell(65);
    cellAt(second, 1, 15, 0).effect = 0x0B;      // B01: back to order 1
    cellAt(second, 1, 15, 0).effectParam = 0x01;
    const SongIR song = songFromModule(
        makeModule(ir::SourceFormat::Mod, 1, {first, second}, {0, 1})
    );
    REQUIRE(song.loop_start_tick == 96);
    REQUIRE(song.duration_ticks == 192);

    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(song, midi2spc::OptimizerConfig{});
    REQUIRE(result.canExportSpc);

    // Render through the emulator. The window after the first pass must still
    // be playing, and be about as loud as the same part of the first pass.
    constexpr double songMilliseconds = 192 * 20.0;   // 20 ms per tick
    constexpr double loopMilliseconds = 96 * 20.0;
    const std::size_t total = msToIndex(songMilliseconds * 3.0);
    SNES_SPC* emulator = spc_new();
    REQUIRE(emulator != nullptr);
    REQUIRE(spc_load_spc(
        emulator,
        result.spc.data.data(),
        static_cast<long>(result.spc.data.size())
    ) == nullptr);
    spc_clear_echo(emulator);
    std::vector<short> pcm(total);
    spc_play(emulator, static_cast<int>(total), pcm.data());
    spc_delete(emulator);

    const double firstPass = meanSquare(
        pcm,
        msToIndex(loopMilliseconds + 200.0),
        msToIndex(loopMilliseconds + 1'800.0)
    );
    const double afterJump = meanSquare(
        pcm,
        msToIndex(songMilliseconds + 200.0),
        msToIndex(songMilliseconds + 1'800.0)
    );
    CHECK(afterJump > 0.0);
    CHECK(afterJump > 0.5 * firstPass);
    CHECK(afterJump < 2.0 * firstPass);
}

namespace {

// Libxmp effect codes for the cases below (see core/src/TrackerEffects.h).
constexpr std::uint8_t kEffectPortaUp = 0x01;
constexpr std::uint8_t kEffectVolSlide = 0x0A;
constexpr std::uint8_t kEffectChannelVolume = 0x80;  // IT Mxx
constexpr std::uint8_t kEffectChannelSlide = 0x81;   // IT Nxx
constexpr std::uint8_t kEffectRowDelay = 0x88;       // IT SEx

std::vector<midi2spc::ir::Event> eventsOf(
    const midi2spc::tracker::UnrolledTracker& unrolled,
    ir::EventKind kind
) {
    std::vector<midi2spc::ir::Event> found;
    for (const midi2spc::ir::Event& event : unrolled.song.events) {
        if (event.kind == kind && event.channel == 0) {
            found.push_back(event);
        }
    }
    return found;
}

} // namespace

TEST_CASE("Note-less effect rows continue the sounding note", "[tracker][edge]") {
    Pattern pattern = makePattern(2, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    cellAt(pattern, 1, 1, 0).effect = kEffectVolSlide;
    cellAt(pattern, 1, 1, 0).effectParam = 0x01;   // down one step per tick
    const TrackerModule module =
        makeModule(ir::SourceFormat::Mod, 1, {pattern}, {0});

    const auto unrolled = midi2spc::tracker::unrollTracker(module);
    CHECK(eventsOf(unrolled, ir::EventKind::NoteOn).size() == 1);
    std::vector<int> later;
    for (const ir::Event& volume : eventsOf(unrolled, ir::EventKind::Volume)) {
        if (volume.tick >= 6) {
            later.push_back(volume.value);
        }
    }
    REQUIRE(later.size() >= 3);
    CHECK(later.back() < later.front());
}

TEST_CASE("IT channel volume Mxx scales the sounding note", "[tracker][edge]") {
    Pattern pattern = makePattern(2, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    cellAt(pattern, 1, 1, 0).effect = kEffectChannelVolume;
    cellAt(pattern, 1, 1, 0).effectParam = 32;   // half of 64
    TrackerModule module =
        makeModule(ir::SourceFormat::It, 1, {pattern}, {0});
    module.song.channels[0].initialVolume = 64;

    const auto unrolled = midi2spc::tracker::unrollTracker(module);
    const auto notes = eventsOf(unrolled, ir::EventKind::NoteOn);
    REQUIRE(notes.size() == 1);
    // The note's starting level is its NoteOn velocity; later changes are
    // Volume events.
    CHECK(notes.front().velocity >= 120);
    int after = -1;
    for (const ir::Event& volume : eventsOf(unrolled, ir::EventKind::Volume)) {
        if (volume.tick >= 6) {
            after = volume.value;
        }
    }
    CHECK(after >= 60);
    CHECK(after <= 68);
}

TEST_CASE("IT channel slide Nxx fades the channel volume per tick", "[tracker][edge]") {
    Pattern pattern = makePattern(2, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    cellAt(pattern, 1, 1, 0).effect = kEffectChannelSlide;
    cellAt(pattern, 1, 1, 0).effectParam = 0x02;   // down two steps per tick
    const TrackerModule module =
        makeModule(ir::SourceFormat::It, 1, {pattern}, {0});

    const auto unrolled = midi2spc::tracker::unrollTracker(module);
    std::vector<int> later;
    for (const ir::Event& volume : eventsOf(unrolled, ir::EventKind::Volume)) {
        if (volume.tick >= 6) {
            later.push_back(volume.value);
        }
    }
    REQUIRE(later.size() >= 3);
    for (std::size_t index = 1; index < later.size(); ++index) {
        CHECK(later[index] <= later[index - 1]);
    }
    CHECK(later.back() < later.front());
}

TEST_CASE("IT row delay SEx holds the row for x extra rows", "[tracker][edge]") {
    Pattern pattern = makePattern(2, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    cellAt(pattern, 1, 0, 0).effect = kEffectRowDelay;
    cellAt(pattern, 1, 0, 0).effectParam = 2;
    cellAt(pattern, 1, 1, 0) = noteCell(62);
    const TrackerModule module =
        makeModule(ir::SourceFormat::It, 1, {pattern}, {0});

    const auto unrolled = midi2spc::tracker::unrollTracker(module);
    std::vector<std::int64_t> starts;
    for (const ir::Event& note : eventsOf(unrolled, ir::EventKind::NoteOn)) {
        starts.push_back(note.tick);
    }
    REQUIRE(starts.size() == 2);
    CHECK(starts[0] == 0);
    // Speed 6, held for two extra rows: the next row starts after 3 rows.
    CHECK(starts[1] == 18);
}

TEST_CASE("Degenerate loops condition to aligned, pitch-true entries", "[tracker][edge]") {
    struct Loop {
        std::uint32_t start;
        std::uint32_t end;
        const char* name;
    };
    const Loop loops[] = {
        {100, 100, "zero-length"},
        {100, 101, "one-frame"},
        {100, 102, "two-frame"},
        {0, 500, "whole sample"},
    };
    for (const Loop& loop : loops) {
        INFO(loop.name);
        Pattern pattern = makePattern(1, 1);
        cellAt(pattern, 1, 0, 0) = noteCell(60);
        TrackerModule module =
            makeModule(ir::SourceFormat::Mod, 1, {pattern}, {0});
        ir::Sample& sample = module.song.samples[0];
        sample.loop = ir::LoopMode::Forward;
        sample.loopStart = loop.start;
        sample.loopEnd = loop.end;

        const midi2spc::tracker::TrackerSamplePlan plan =
            midi2spc::tracker::buildTrackerSamplePlan(module);
        REQUIRE(plan.entries.size() == 1);
        const midi2spc::EmbeddedSample& entry = plan.entries[0];
        const midi2spc::tracker::SampleSlot& slot = plan.slots[0];
        CHECK(entry.pcm.size() % 16 == 0);
        if (entry.loop) {
            CHECK(entry.loopStart % 16 == 0);
            CHECK((entry.loopEnd - entry.loopStart) % 16 == 0);
        }
        // Stored rate times the loop-stretch pitch, divided by the frame scale,
        // is the source rate: the played pitch is unchanged within 1 cent.
        const double played = entry.sampleRate *
            std::exp2(entry.fineCents / 1200.0) / slot.frameScale;
        CHECK(std::abs(1200.0 * std::log2(played / 8363.0)) < 1.0);
    }
}

TEST_CASE("Extreme slides keep the sounding key within the playable range", "[tracker][edge]") {
    for (const ir::SourceFormat format :
         {ir::SourceFormat::Mod, ir::SourceFormat::Xm}) {
        INFO((format == ir::SourceFormat::Mod ? "Amiga periods" : "linear"));
        Pattern pattern = makePattern(200, 1);
        cellAt(pattern, 1, 0, 0) = noteCell(60);
        for (int row = 1; row < 200; ++row) {
            cellAt(pattern, 1, row, 0).effect = kEffectPortaUp;
            cellAt(pattern, 1, row, 0).effectParam = 0xFF;
        }
        const TrackerModule module = makeModule(format, 1, {pattern}, {0});
        const auto unrolled = midi2spc::tracker::unrollTracker(module);
        REQUIRE(unrolled.usage.maxKey.size() == 1);
        CHECK(unrolled.usage.maxKey[0] >= 60);
        CHECK(unrolled.usage.maxKey[0] <= 60 + 24);
        CHECK(std::isfinite(unrolled.stats.maxPitchCents));
    }
}

TEST_CASE("Ramps of tracker controllers thin to audible steps and keep their end",
          "[tracker][sequence]") {
    SongIR song;
    song.source_format = ir::SourceFormat::Xm;
    song.ticks_per_quarter_note = 24;
    song.duration_ticks = 200;
    std::vector<CompactSequenceEvent> events;
    for (int tick = 0; tick < 100; ++tick) {
        CompactSequenceEvent event;
        event.tick = tick;
        event.milliseconds = tick * 20.0;
        event.channel = 0;
        event.op = CompactSequenceOp::Controller;
        event.controller = kTrackerStereoController;
        // Volume falls one step per tick, pan stays centred.
        event.value = (127 - tick) * 256 + 64;
        events.push_back(event);
    }
    OptimizerConfig config;
    config.enableSequenceCompression = true;
    config.forceLossySequenceCompression = true;
    const SequenceCompactionResult result =
        SequenceCompactor(config).compact(song, events);

    std::vector<int> kept;
    for (const SequenceBar& bar : result.mainBars) {
        for (const CompactSequenceEvent& event : bar.events) {
            if (event.op == CompactSequenceOp::Controller) {
                kept.push_back(event.value);
            }
        }
    }
    for (const SequenceSubroutine& routine : result.subroutines) {
        for (const CompactSequenceEvent& event : routine.events) {
            if (event.op == CompactSequenceOp::Controller) {
                kept.push_back(event.value);
            }
        }
    }
    REQUIRE(!kept.empty());
    CHECK(kept.size() < 50);
    CHECK(kept.back() == (127 - 99) * 256 + 64);
}

TEST_CASE("A pitch sweep thins to a step per tick, never to held steps",
          "[tracker][sequence][portamento]") {
    SongIR song;
    song.source_format = ir::SourceFormat::S3m;
    song.ticks_per_quarter_note = 24;
    song.duration_ticks = 200;
    std::vector<CompactSequenceEvent> events;
    for (int tick = 0; tick < 40; ++tick) {
        CompactSequenceEvent event;
        event.tick = tick;
        event.milliseconds = tick * 20.0;
        event.channel = 0;
        event.op = CompactSequenceOp::PitchSlide;
        // A glide of about 80 cents per tick, in 1/256 semitone.
        event.value = tick * 205;
        events.push_back(event);
    }
    OptimizerConfig config;
    config.enableSequenceCompression = true;
    config.forceLossySequenceCompression = true;
    config.trackerThinningScale = 4;
    const SequenceCompactionResult result =
        SequenceCompactor(config).compact(song, events);

    std::vector<int> kept;
    for (const SequenceBar& bar : result.mainBars) {
        for (const CompactSequenceEvent& event : bar.events) {
            if (event.op == CompactSequenceOp::PitchSlide) {
                kept.push_back(event.value);
            }
        }
    }
    // A held pitch would keep one event in six and step the glide by 480 cents.
    CHECK(kept.size() >= 38);
    REQUIRE(!kept.empty());
    CHECK(kept.back() == 39 * 205);
}

namespace {

// Four 40000-frame loops at 32 kHz, one per channel: 90 KB of BRR at full rate.
TrackerModule fourLoopModule() {
    Pattern pattern = makePattern(2, 4);
    TrackerModule module =
        makeModule(ir::SourceFormat::It, 4, {pattern}, {0});
    const ir::Instrument base = module.song.instruments.front();
    const ir::Sample templateSample = module.song.samples.front();
    for (int index = 0; index < 4; ++index) {
        if (index > 0) {
            ir::Instrument instrument = base;
            instrument.subs.front().sampleIndex = index;
            module.song.instruments.push_back(instrument);
            module.song.samples.push_back(templateSample);
        }
        ir::Sample& long_ = module.song.samples[static_cast<std::size_t>(index)];
        long_.pcm.assign(40'000, 0);
        // Distinct waveforms: identical samples would share one BRR entry.
        const double period = 64.0 + 13.0 * index;
        for (std::size_t frame = 0; frame < long_.pcm.size(); ++frame) {
            long_.pcm[frame] = static_cast<std::int16_t>(
                8000.0 * std::sin(2.0 * kPi * static_cast<double>(frame) / period)
            );
        }
        long_.c5Speed = 32'000.0;
        long_.loop = ir::LoopMode::Forward;
        long_.loopStart = 0;
        long_.loopEnd = 40'000;
    }
    for (int channel = 0; channel < 4; ++channel) {
        Cell cell = noteCell(60);
        cell.instrument = static_cast<std::uint8_t>(channel + 1);
        cellAt(module.patterns[0], 4, 0, channel) = cell;
    }
    return module;
}

// One 600000-frame loop at 32 kHz, played once: 337 KB of BRR at full rate,
// about 84 KB at 8 kHz and about 42 KB at 4 kHz.
TrackerModule longLoopModule() {
    Pattern pattern = makePattern(2, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    TrackerModule module =
        makeModule(ir::SourceFormat::It, 1, {pattern}, {0});
    ir::Sample& sample = module.song.samples.front();
    sample.pcm.resize(600'000);
    for (std::size_t frame = 0; frame < sample.pcm.size(); ++frame) {
        sample.pcm[frame] = static_cast<std::int16_t>(
            8000.0 * std::sin(2.0 * kPi * static_cast<double>(frame) / 97.0)
        );
    }
    sample.c5Speed = 32'000.0;
    sample.loop = ir::LoopMode::Forward;
    sample.loopStart = 0;
    sample.loopEnd = 600'000;
    return module;
}

} // namespace

TEST_CASE("An oversized sample set fits ARAM by lowering its stored rate", "[tracker][fit]") {
    const TrackerModule module = fourLoopModule();
    const midi2spc::TrackerCompileResult converted =
        midi2spc::compileTrackerModule(module, OptimizerConfig{});
    CHECK(converted.report.brrBytesAtFullRate > AramBudget::capacity);
    CHECK(converted.report.sampleRateReduced);
    CHECK(converted.report.sampleRateCap < 32'000);
    CHECK(converted.report.fitAttempts >= 2);
    CHECK(converted.compilation.canExportSpc);
    CHECK(converted.report.budget.used() <= AramBudget::capacity);
    for (const midi2spc::EmbeddedSample& entry : converted.song.embedded_samples) {
        if (entry.loop) {
            CHECK(entry.loopStart % 16 == 0);
            CHECK((entry.loopEnd - entry.loopStart) % 16 == 0);
        }
    }
    requireValidSpc(converted.compilation.spc.data);
}

TEST_CASE("Balanced downsampling stores no tracker sample below 8 kHz",
          "[tracker][fit]") {
    const midi2spc::TrackerCompileResult converted =
        midi2spc::compileTrackerModule(fourLoopModule(), OptimizerConfig{});
    REQUIRE(converted.report.sampleRateReduced);
    CHECK(converted.compilation.canExportSpc);
    CHECK(converted.report.sampleRateCap >= 8'000);
    for (const midi2spc::EmbeddedSample& entry : converted.song.embedded_samples) {
        CHECK(entry.sampleRate >= 8'000);
    }
}

TEST_CASE("Off keeps every tracker sample at full rate and reports the overflow",
          "[tracker][fit]") {
    OptimizerConfig config;
    config.trackerSampleDownsampling = midi2spc::TrackerSampleDownsampling::Off;
    const midi2spc::TrackerCompileResult converted =
        midi2spc::compileTrackerModule(fourLoopModule(), config);
    CHECK_FALSE(converted.report.sampleRateReduced);
    CHECK(converted.report.fitAttempts == 1);
    CHECK_FALSE(converted.compilation.canExportSpc);
    CHECK(converted.report.budget.used() > AramBudget::capacity);
    for (const midi2spc::EmbeddedSample& entry : converted.song.embedded_samples) {
        CHECK(entry.sampleRate == 32'000);
    }
}

TEST_CASE("Maximum downsampling fits a module that overflows at 8 kHz",
          "[tracker][fit]") {
    const TrackerModule module = longLoopModule();
    const midi2spc::TrackerCompileResult balanced =
        midi2spc::compileTrackerModule(module, OptimizerConfig{});
    CHECK_FALSE(balanced.compilation.canExportSpc);

    OptimizerConfig config;
    config.trackerSampleDownsampling = midi2spc::TrackerSampleDownsampling::Maximum;
    const midi2spc::TrackerCompileResult maximum =
        midi2spc::compileTrackerModule(module, config);
    REQUIRE(maximum.compilation.canExportSpc);
    CHECK(maximum.report.sampleRateCap < 8'000);
    CHECK(maximum.report.sampleRateCap >= 4'000);
    requireValidSpc(maximum.compilation.spc.data);
}

TEST_CASE("Preview segments fit their samples down to the chosen floor only",
          "[tracker][preview]") {
    SongIR song = songFromModule(fourLoopModule());
    REQUIRE(midi2spc::referencedEmbeddedBrrBytes(song) > 64'000);
    midi2spc::fitEmbeddedSamplesToBudget(song, 1, 8'000);
    for (const Track& track : song.tracks) {
        for (const Note& note : track.notes) {
            const auto path = midi2spc::parseEmbeddedPath(note.bundled_sample_path);
            if (path && path->sample >= 0) {
                CHECK(song.embedded_samples[static_cast<std::size_t>(path->sample)]
                          .sampleRate >= 8'000);
            }
        }
    }
}

TEST_CASE("A small module keeps the full sample rate", "[tracker][fit]") {
    Pattern pattern = makePattern(2, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    const TrackerModule module =
        makeModule(ir::SourceFormat::It, 1, {pattern}, {0});
    const midi2spc::TrackerCompileResult converted =
        midi2spc::compileTrackerModule(module, OptimizerConfig{});
    CHECK(converted.compilation.canExportSpc);
    CHECK(converted.report.fitAttempts == 1);
    CHECK(converted.report.sampleRateCap == 32'000);
    CHECK_FALSE(converted.report.sampleRateReduced);
}

namespace {

// Pitch events of one channel in tick order: cents from the sounding key.
std::vector<int> pitchesOf(const midi2spc::tracker::UnrolledTracker& unrolled) {
    std::vector<int> cents;
    for (const ir::Event& event : unrolled.song.events) {
        if (event.kind == ir::EventKind::Pitch && event.channel == 0) {
            cents.push_back(event.value);
        }
    }
    return cents;
}

// Counts the samples at full scale and reads the peak of `milliseconds` of
// stereo output from the emulator.
struct RenderStats {
    int peak = 0;
    long clipped = 0;
};

RenderStats renderStats(const std::vector<std::uint8_t>& image, int milliseconds) {
    SNES_SPC* emulator = spc_new();
    REQUIRE(emulator != nullptr);
    REQUIRE(spc_load_spc(
        emulator,
        image.data(),
        static_cast<long>(image.size())
    ) == nullptr);
    spc_clear_echo(emulator);
    std::vector<short> pcm(msToIndex(milliseconds));
    spc_play(emulator, static_cast<int>(pcm.size()), pcm.data());
    spc_delete(emulator);
    RenderStats stats;
    for (const short value : pcm) {
        stats.peak = std::max(stats.peak, std::abs(static_cast<int>(value)));
        if (value >= 32767 || value <= -32768) {
            ++stats.clipped;
        }
    }
    return stats;
}

} // namespace

TEST_CASE("S3M tone portamento slides to its target without retriggering",
          "[tracker][s3m][portamento]") {
    Pattern pattern = makePattern(3, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    Cell& slide = cellAt(pattern, 1, 1, 0);
    slide.note = 65;                // E-4, key 64
    slide.effect = 0x03;            // Gxx: tone portamento
    slide.effectParam = 0x20;       // 32 units a tick, so the slide ends inside its row
    const TrackerModule module =
        makeModule(ir::SourceFormat::S3m, 1, {pattern}, {0});

    const auto unrolled = midi2spc::tracker::unrollTracker(module);
    int noteOns = 0;
    for (const ir::Event& event : unrolled.song.events) {
        noteOns += event.kind == ir::EventKind::NoteOn && event.channel == 0 ? 1 : 0;
    }
    CHECK(noteOns == 1);
    const std::vector<int> cents = pitchesOf(unrolled);
    REQUIRE(!cents.empty());
    for (std::size_t index = 1; index < cents.size(); ++index) {
        CHECK(cents[index] >= cents[index - 1]);
    }
    // Four semitones above the struck key, reached and held.
    CHECK(std::abs(cents.back() - 400) <= 5);
}

TEST_CASE("Tone portamento with an instrument number resets the volume without a new note",
          "[tracker][s3m][portamento]") {
    Pattern pattern = makePattern(2, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    Cell& slide = cellAt(pattern, 1, 1, 0);
    slide.note = 65;
    slide.instrument = 2;           // the same sample at half the volume
    slide.effect = 0x03;
    slide.effectParam = 0x10;
    TrackerModule module =
        makeModule(ir::SourceFormat::It, 1, {pattern}, {0});
    ir::Instrument quieter = module.song.instruments.front();
    quieter.subs.front().defaultVolume = 32;
    module.song.instruments.push_back(quieter);

    const auto unrolled = midi2spc::tracker::unrollTracker(module);
    CHECK(eventsOf(unrolled, ir::EventKind::NoteOn).size() == 1);
    int later = -1;
    for (const ir::Event& volume : eventsOf(unrolled, ir::EventKind::Volume)) {
        if (volume.tick >= 6) {
            later = volume.value;
        }
    }
    CHECK(later >= 60);
    CHECK(later <= 68);
}

TEST_CASE("S3M shared slide memory lets Fxx recall Exx", "[tracker][s3m][portamento]") {
    Pattern pattern = makePattern(3, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    cellAt(pattern, 1, 1, 0).effect = 0x02;       // E10: slide down 16 per tick
    cellAt(pattern, 1, 1, 0).effectParam = 0x10;
    cellAt(pattern, 1, 2, 0).effect = 0x01;       // F00: slide up from memory
    const TrackerModule module =
        makeModule(ir::SourceFormat::S3m, 1, {pattern}, {0});

    const std::vector<int> cents = pitchesOf(midi2spc::tracker::unrollTracker(module));
    REQUIRE(!cents.empty());
    const int lowest = *std::min_element(cents.begin(), cents.end());
    CHECK(lowest < -100);
    // The F00 row with no parameter slides back up by the remembered 16.
    CHECK(cents.back() > lowest + 100);
}

TEST_CASE("S3M fine slide Fxy moves the pitch once per row", "[tracker][s3m][portamento]") {
    Pattern pattern = makePattern(2, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    cellAt(pattern, 1, 1, 0).effect = 0x01;       // F: slide up
    cellAt(pattern, 1, 1, 0).effectParam = 0xF2;  // fine: 2 units, once
    const TrackerModule module =
        makeModule(ir::SourceFormat::S3m, 1, {pattern}, {0});

    const auto unrolled = midi2spc::tracker::unrollTracker(module);
    int inRow = 0;
    for (const ir::Event& event : unrolled.song.events) {
        if (event.kind == ir::EventKind::Pitch && event.channel == 0 &&
            event.tick >= 6) {
            ++inRow;
        }
    }
    CHECK(inRow == 1);
}

TEST_CASE("S3M volume slide with both nibbles set slides down", "[tracker][s3m][volume]") {
    Pattern pattern = makePattern(2, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    cellAt(pattern, 1, 1, 0).effect = 0x0A;       // Dxy
    cellAt(pattern, 1, 1, 0).effectParam = 0x21;  // up 2 and down 1: ST3 slides down
    const TrackerModule module =
        makeModule(ir::SourceFormat::S3m, 1, {pattern}, {0});

    const auto unrolled = midi2spc::tracker::unrollTracker(module);
    std::vector<int> later;
    for (const ir::Event& volume : unrolled.song.events) {
        if (volume.kind == ir::EventKind::Volume && volume.channel == 0 &&
            volume.tick >= 6) {
            later.push_back(volume.value);
        }
    }
    REQUIRE(later.size() >= 3);
    for (std::size_t index = 1; index < later.size(); ++index) {
        CHECK(later[index] <= later[index - 1]);
    }
}

TEST_CASE("Tracker notes attack over milliseconds, not instantly",
          "[tracker][audio][attack]") {
    Pattern pattern = makePattern(2, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    const TrackerModule module =
        makeModule(ir::SourceFormat::It, 1, {pattern}, {0});
    const midi2spc::TrackerCompileResult converted =
        midi2spc::compileTrackerModule(module, OptimizerConfig{});
    REQUIRE(converted.compilation.canExportSpc);

    const auto frames =
        midi2spc::test::DspEnvelopeProbe::run(converted.compilation.spc.data, 40);
    int quarter = -1;
    int half = -1;
    for (std::size_t ms = 0; ms < frames.size(); ++ms) {
        if (quarter < 0 && frames[ms].envelope[0] >= 0x10) {
            quarter = static_cast<int>(ms);
        }
        if (half < 0 && frames[ms].envelope[0] >= 0x40) {
            half = static_cast<int>(ms);
        }
    }
    REQUIRE(quarter >= 0);
    REQUIRE(half >= 0);
    // An instant attack reaches both levels within one millisecond.
    CHECK(half - quarter >= 1);
}

TEST_CASE("Full-scale tracker samples scale down before BRR encoding",
          "[tracker][audio][headroom]") {
    Pattern pattern = makePattern(2, 2);
    cellAt(pattern, 2, 0, 0) = noteCell(60);
    cellAt(pattern, 2, 0, 1) = noteCell(60);
    TrackerModule module =
        makeModule(ir::SourceFormat::It, 2, {pattern}, {0});
    // Alternating full-scale frames: the pre-emphasis filter reaches 1.35x here.
    ir::Sample& sample = module.song.samples[0];
    for (std::size_t frame = 0; frame < sample.pcm.size(); ++frame) {
        sample.pcm[frame] = frame % 2 == 0 ? 30000 : -30000;
    }
    sample.loop = ir::LoopMode::None;
    sample.isOneShot = true;

    const midi2spc::tracker::TrackerSamplePlan plan =
        midi2spc::tracker::buildTrackerSamplePlan(module);
    REQUIRE(plan.entries.size() == 1);
    CHECK(midi2spc::BrrEncoder::gaussianPreEmphasisPeak(plan.entries[0].pcm) <= 32'000.0 + 1.0);
    CHECK(plan.stats.headroomScaledEntries == 1);

    const midi2spc::TrackerCompileResult converted =
        midi2spc::compileTrackerModule(module, OptimizerConfig{});
    REQUIRE(converted.compilation.canExportSpc);
    const RenderStats output = renderStats(converted.compilation.spc.data, 300);
    CHECK(output.clipped == 0);
    CHECK(output.peak < 32'767);
}

TEST_CASE("IT sustain loops are read from the sample headers",
          "[tracker][loader][sustain]") {
    const auto put32 = [](std::vector<std::uint8_t>& file, std::size_t at,
                          std::uint32_t value) {
        for (std::size_t byte = 0; byte < 4; ++byte) {
            file[at + byte] = static_cast<std::uint8_t>(value >> (8 * byte));
        }
    };
    std::vector<std::uint8_t> file(0x260, 0);
    file[0] = 'I';
    file[1] = 'M';
    file[2] = 'P';
    file[3] = 'M';
    file[0x24] = 2;                  // two samples, no orders or instruments
    put32(file, 0xC0, 0x100);        // sample 1 header
    put32(file, 0xC4, 0x200);        // sample 2 header
    for (const std::size_t header : {std::size_t{0x100}, std::size_t{0x200}}) {
        file[header] = 'I';
        file[header + 1] = 'M';
        file[header + 2] = 'P';
        file[header + 3] = 'S';
    }
    put32(file, 0x140, 10);          // sample 1: sustain 10..20
    put32(file, 0x144, 20);
    put32(file, 0x240, 5);           // sample 2: empty sustain loop
    put32(file, 0x244, 5);

    const auto loops = midi2spc::tracker::parseItSustainLoops(file);
    REQUIRE(loops.size() == 2);
    REQUIRE(loops[0].has_value());
    CHECK(loops[0]->start == 10);
    CHECK(loops[0]->end == 20);
    CHECK_FALSE(loops[1].has_value());
    CHECK(midi2spc::tracker::parseItSustainLoops(std::vector<std::uint8_t>(0x100, 0)).empty());
}

TEST_CASE("An envelope that runs on after key-off keeps its note ringing",
          "[tracker][release]") {
    // The volume envelope has no loop, so key-off does not fade the note: the
    // envelope falls on for 120 ticks. The S-DSP release must follow that decay
    // rather than cut the voice at key-off.
    Pattern pattern = makePattern(40, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    cellAt(pattern, 1, 4, 0).note = 0x81;   // XMP_KEY_OFF on row 4 (tick 24)
    TrackerModule module = makeModule(ir::SourceFormat::It, 1, {pattern}, {0});
    ir::Envelope& envelope = module.song.instruments.front().volumeEnvelope;
    envelope.enabled = true;
    envelope.points = {{0, 64}, {120, 0}};

    const SongIR song = songFromModule(module);
    REQUIRE(!song.tracks.empty());
    REQUIRE(!song.tracks.front().notes.empty());
    const midi2spc::Note& note = song.tracks.front().notes.front();
    CHECK(note.duration_ticks == 24);
    CHECK(note.release_ticks > 0.0);

    const midi2spc::TrackerCompileResult converted =
        midi2spc::compileTrackerModule(module, OptimizerConfig{});
    REQUIRE(converted.compilation.canExportSpc);
    CHECK(countReleaseOps(converted.compilation.spc.data) > 0);
    const auto frames =
        midi2spc::test::DspEnvelopeProbe::run(converted.compilation.spc.data, 900);
    const int sustained = frames[470].envelope[0];
    const int releasing = frames[630].envelope[0];
    CHECK(sustained > 0x40);
    CHECK(releasing >= sustained / 2);
}

TEST_CASE("Repeats of a 20-row pattern at speed 1 fold into shared subroutines",
          "[tracker][endtoend][sequence]") {
    // At speed 1 a 20-row pattern is 20 ticks long, so fixed 96-tick bars cut
    // each repeat differently. Bars that start at pattern rows fold the repeats.
    Pattern pattern = makePattern(20, 1);
    for (int row = 0; row < 20; row += 2) {
        cellAt(pattern, 1, row, 0) = noteCell(60 + row % 5);
    }
    TrackerModule module =
        makeModule(ir::SourceFormat::It, 1, {pattern, pattern, pattern, pattern}, {0, 1, 2, 3});
    module.initialSpeed = 1;

    const midi2spc::TrackerCompileResult converted =
        midi2spc::compileTrackerModule(module, OptimizerConfig{});

    REQUIRE(converted.compilation.canExportSpc);
    CHECK(converted.report.sequenceSubroutines > 0);
    CHECK(converted.report.sequenceBytes < converted.report.rawSequenceBytes);
}

TEST_CASE("Echo consolidation reverts when its echo buffer costs more than it saves",
          "[tracker][endtoend][echo][fit]") {
    Pattern pattern = makePattern(20, 2);
    for (int row = 0; row < 16; row += 2) {
        cellAt(pattern, 2, row, 0) = noteCell(60 + (row / 2) % 4);
        Cell echo = noteCell(60 + (row / 2) % 4);
        echo.volume = 33;
        cellAt(pattern, 2, row + 2, 1) = echo;
    }
    const TrackerModule module = makeModule(ir::SourceFormat::It, 2, {pattern}, {0});
    OptimizerConfig echoing;
    echoing.detectEchoChannels = true;

    const midi2spc::TrackerCompileResult echoed =
        midi2spc::compileTrackerModule(module, echoing);
    const midi2spc::TrackerCompileResult plain =
        midi2spc::compileTrackerModule(module, OptimizerConfig{});

    CHECK(echoed.report.echoChannelsConsolidated == 0);
    CHECK(echoed.report.echoChannelsReverted == 1);
    CHECK(echoed.compilation.spc.aramBudget.echo_buffer == 0);
    CHECK(echoed.compilation.spc.aramBudget.used() ==
          plain.compilation.spc.aramBudget.used());
}

namespace {

// Operand sizes of the sequence opcodes (see SpcOp). Zero for an opcode the
// encoder does not emit.
std::size_t sequenceOpSize(std::uint8_t op) {
    namespace SpcOp = midi2spc::SpcOp;
    if (op >= SpcOp::ShortWait) {
        return 1;
    }
    if (op >= SpcOp::Family) {
        constexpr std::array<std::size_t, 8> sizes = {1, 5, 4, 3, 3, 3, 2, 2};
        return sizes[(op >> 3) & 7];
    }
    switch (op) {
        case SpcOp::End:
        case SpcOp::Return:
            return 1;
        case SpcOp::Wait:
            return 2;
        case SpcOp::Call:
        case SpcOp::Jump:
            return 3;
        case SpcOp::Patch:
            return 4;
        case SpcOp::SetVoice:
            return 8;
        default:
            return 0;
    }
}

// The opcodes of the sequence region (subroutines, then the main sequence),
// in order, with their operands skipped.
std::vector<std::uint8_t> sequenceOps(const midi2spc::SpcDriverImage& image) {
    std::vector<std::uint8_t> ops;
    std::size_t index = image.codeBytes;
    while (index < image.bytes.size()) {
        const std::uint8_t op = image.bytes[index];
        const std::size_t size = sequenceOpSize(op);
        REQUIRE(size > 0);
        ops.push_back(op);
        index += size;
    }
    return ops;
}

// A stereo note on `channel` with the given left and right volumes.
CompactSequenceEvent noteAt(double milliseconds, int channel, int left, int right) {
    CompactSequenceEvent event;
    event.op = CompactSequenceOp::NoteOn;
    event.milliseconds = milliseconds;
    event.channel = channel;
    event.pitch = 60;
    event.velocity = 100;
    event.velocityLeft = left;
    event.velocityRight = right;
    return event;
}

// A stereo volume controller on `channel`, as the tracker unroller emits.
CompactSequenceEvent volumeAt(double milliseconds, int channel, int left, int right) {
    CompactSequenceEvent event;
    event.op = CompactSequenceOp::Controller;
    event.milliseconds = milliseconds;
    event.channel = channel;
    event.controller = kTrackerStereoController;
    event.velocityLeft = left;
    event.velocityRight = right;
    return event;
}

// Encodes events as one main bar, with no subroutines and no loop.
midi2spc::SpcDriverImage encodeMain(std::vector<CompactSequenceEvent> events) {
    SequenceCompactionResult compaction;
    SequenceBar bar;
    bar.events = std::move(events);
    compaction.mainBars.push_back(bar);
    const std::vector<midi2spc::EncoderSample> samples(1);
    return midi2spc::encodeSpcDriver(compaction, samples, {});
}

} // namespace

TEST_CASE("Repeated notes at one volume send NoteOnSameVol without volume bytes",
          "[tracker][sequence]") {
    // Channel 2: SetSample 0x72, NoteOn 0x4A, NoteOnSameVol 0x5A, 50 ms short
    // waits 0xB2, End 0x00.
    const std::vector<std::uint8_t> expected = {
        0x72, 0x4A, 0xB2, 0x5A, 0xB2, 0x5A, 0xB2, 0x5A, 0x00};
    const auto image = encodeMain({
        noteAt(0, 2, 90, 40), noteAt(50, 2, 90, 40),
        noteAt(100, 2, 90, 40), noteAt(150, 2, 90, 40)});
    CHECK(sequenceOps(image) == expected);
}

TEST_CASE("A volume change sends VolumeSet and the next note at it is compact",
          "[tracker][sequence]") {
    const std::vector<std::uint8_t> expected = {
        0x72, 0x4A, 0xB2, 0x6A, 0xB2, 0x5A, 0x00};
    const auto image = encodeMain({
        noteAt(0, 2, 90, 40), volumeAt(50, 2, 60, 60), noteAt(100, 2, 60, 60)});
    CHECK(sequenceOps(image) == expected);
}

TEST_CASE("A volume controller that repeats the channel volume sends nothing",
          "[tracker][sequence]") {
    // The second controller finds the registers already at 60/60: only its
    // 10 ms wait remains.
    const std::vector<std::uint8_t> expected = {
        0x72, 0x4A, 0xB2, 0x6A, 0x8A, 0x00};
    const auto image = encodeMain({
        noteAt(0, 2, 90, 40), volumeAt(50, 2, 60, 60), volumeAt(60, 2, 60, 60)});
    CHECK(sequenceOps(image) == expected);
}

TEST_CASE("A subroutine call forgets the channel volume", "[tracker][sequence]") {
    // Routine: SetSample, NoteOn, 100 ms wait, Return. Main: Call, then the
    // note after the call sends its volume again (NoteOn, not NoteOnSameVol).
    SequenceCompactionResult compaction;
    SequenceSubroutine routine;
    routine.events = {noteAt(0, 0, 90, 40)};
    routine.startMilliseconds = 0.0;
    routine.endMilliseconds = 100.0;
    compaction.subroutines.push_back(routine);
    SequenceBar call;
    call.signature = 0;
    call.startMilliseconds = 0.0;
    call.endMilliseconds = 100.0;
    SequenceBar after;
    after.events = {noteAt(100, 0, 90, 40)};
    after.startMilliseconds = 100.0;
    after.endMilliseconds = 200.0;
    compaction.mainBars = {call, after};
    const std::vector<midi2spc::EncoderSample> samples(1);
    const auto image = midi2spc::encodeSpcDriver(compaction, samples, {});

    const std::vector<std::uint8_t> expected = {
        0x70, 0x48, 0xE4, 0x06, 0x05, 0x70, 0x48, 0x00};
    CHECK(sequenceOps(image) == expected);
}

TEST_CASE("A loop target forgets the channel volume", "[tracker][sequence]") {
    SequenceCompactionResult compaction;
    SequenceBar first;
    first.events = {noteAt(0, 0, 90, 40)};
    first.startMilliseconds = 0.0;
    first.endMilliseconds = 100.0;
    SequenceBar target;
    target.events = {noteAt(100, 0, 90, 40)};
    target.startMilliseconds = 100.0;
    target.endMilliseconds = 200.0;
    compaction.mainBars = {first, target};
    midi2spc::SpcDriverParameters parameters;
    parameters.loop.enabled = true;
    parameters.loop.startMilliseconds = 100.0;
    parameters.loop.durationMilliseconds = 200.0;
    const std::vector<midi2spc::EncoderSample> samples(1);
    const auto image = midi2spc::encodeSpcDriver(compaction, samples, parameters);

    // The target re-sends SetSample and the full NoteOn, then Jump 0x0C.
    const std::vector<std::uint8_t> expected = {
        0x70, 0x48, 0xE4, 0x70, 0x48, 0xE4, 0x0C};
    CHECK(sequenceOps(image) == expected);
}

TEST_CASE("Waits up to 127 ms are one byte and longer waits two",
          "[tracker][sequence]") {
    const std::vector<std::uint8_t> expected = {
        0xFF, 0x70, 0x48, 0x01, 0x58, 0x00};
    const auto image = encodeMain({noteAt(127, 0, 90, 40), noteAt(327, 0, 90, 40)});
    CHECK(sequenceOps(image) == expected);
}

TEST_CASE("NoteOff and a pitch slide each use one channel-packed opcode",
          "[tracker][sequence]") {
    CompactSequenceEvent slide;
    slide.op = CompactSequenceOp::PitchSlide;
    slide.milliseconds = 20.0;
    slide.channel = 1;
    CompactSequenceEvent off;
    off.op = CompactSequenceOp::NoteOff;
    off.milliseconds = 40.0;
    off.channel = 1;
    // SetSample 0x71, NoteOn 0x49, wait 0x94, PitchSet 0x61, wait, NoteOff 0x41.
    const std::vector<std::uint8_t> expected = {
        0x71, 0x49, 0x94, 0x61, 0x94, 0x41, 0x00};
    const auto image = encodeMain({noteAt(0, 1, 90, 40), slide, off});
    CHECK(sequenceOps(image) == expected);
}

TEST_CASE("Notes at one volume leave the S-DSP volume registers unchanged",
          "[tracker][endtoend][sequence]") {
    Pattern pattern = makePattern(8, 1);
    for (int row = 0; row < 8; row += 2) {
        cellAt(pattern, 1, row, 0) = noteCell(60);
    }
    const SongIR song = songFromModule(makeModule(ir::SourceFormat::It, 1, {pattern}, {0}));
    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(song, OptimizerConfig{});
    REQUIRE(result.canExportSpc);

    // Runs the image one millisecond at a time. Each voice's volume must not
    // change while it sounds: the notes after the first send NoteOnSameVol.
    SNES_SPC* emulator = spc_new();
    REQUIRE(emulator != nullptr);
    REQUIRE(spc_load_spc(
        emulator,
        result.spc.data.data(),
        static_cast<long>(result.spc.data.size())
    ) == nullptr);
    spc_clear_echo(emulator);
    constexpr std::size_t dspOffset = 0x10100;
    std::vector<std::uint8_t> state(kSpcSize);
    std::vector<short> pcm(msToIndex(1));
    std::array<std::uint8_t, 8> previousEnvx{};
    std::array<int, 8> lastLeft{};
    std::array<int, 8> lastRight{};
    lastLeft.fill(-1);
    lastRight.fill(-1);
    int onsets = 0;
    bool volumeChanged = false;
    bool silentNote = false;
    for (int millisecond = 0; millisecond < 2000; ++millisecond) {
        spc_play(emulator, static_cast<int>(pcm.size()), pcm.data());
        spc_save_spc(emulator, state.data());
        for (std::size_t voice = 0; voice < 8; ++voice) {
            const std::size_t base = dspOffset + voice * 0x10;
            const std::uint8_t envx = state[base + 0x08];
            if (previousEnvx[voice] == 0 && envx != 0) {
                ++onsets;
            }
            if (envx != 0) {
                const int left = state[base];
                const int right = state[base + 1];
                silentNote = silentNote || (left == 0 && right == 0);
                if (lastLeft[voice] >= 0 &&
                    (left != lastLeft[voice] || right != lastRight[voice])) {
                    volumeChanged = true;
                }
                lastLeft[voice] = left;
                lastRight[voice] = right;
            }
            previousEnvx[voice] = envx;
        }
    }
    spc_delete(emulator);

    CHECK(onsets >= 2);
    CHECK_FALSE(volumeChanged);
    CHECK_FALSE(silentNote);
}

TEST_CASE("Identical bars on two voices share one per-voice routine",
          "[tracker][sequence][pervoice]") {
    // Voices 0 and 1 play the same 500 ms bar in each of three windows: all six
    // windows are one routine, called by both voices.
    SequenceCompactionResult compaction;
    for (int window = 0; window < 3; ++window) {
        const double start = 500.0 * window;
        SequenceBar bar;
        bar.events = {noteAt(start, 0, 90, 40), noteAt(start, 1, 90, 40)};
        bar.startMilliseconds = start;
        bar.endMilliseconds = start + 500.0;
        compaction.mainBars.push_back(bar);
    }
    const std::vector<midi2spc::EncoderSample> samples(1);
    const midi2spc::SpcDriverImage image =
        midi2spc::encodePerVoiceDriver(compaction, samples, {});

    CHECK(image.perVoice);
    CHECK(image.subroutineCount == 1);
}

TEST_CASE("Tracker songs keep the single sequence stream unless asked",
          "[tracker][sequence][pervoice]") {
    Pattern pattern = makePattern(8, 2);
    cellAt(pattern, 2, 0, 0) = noteCell(60);
    cellAt(pattern, 2, 0, 1) = noteCell(64);
    const SongIR song = songFromModule(
        makeModule(ir::SourceFormat::It, 2, {pattern}, {0})
    );
    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(song, OptimizerConfig{});

    CHECK_FALSE(result.spc.perVoiceSequence);
}

namespace {

// A tracker song with one channel per sample. Each sample is a looping tone of
// `frames` frames, with its own period so no two samples share their content.
SongIR multiSampleSong(int channels, std::size_t frames) {
    constexpr int kRows = 32;
    Pattern pattern = makePattern(kRows, channels);
    for (int row = 0; row < kRows; ++row) {
        for (int channel = 0; channel < channels; ++channel) {
            Cell cell = noteCell(48 + (row * 5 + channel * 7) % 24);
            cell.instrument = channel + 2;
            cellAt(pattern, channels, row, channel) = cell;
        }
    }
    TrackerModule module =
        makeModule(ir::SourceFormat::It, channels, {pattern}, {0});
    const ir::Instrument base = module.song.instruments.front();
    for (int channel = 0; channel < channels; ++channel) {
        ir::Sample sample;
        sample.pcm.resize(frames);
        const double period = 64.0 + 7.0 * channel;
        for (std::size_t frame = 0; frame < frames; ++frame) {
            sample.pcm[frame] = static_cast<std::int16_t>(
                8000.0 * std::sin(2.0 * kPi * static_cast<double>(frame) / period)
            );
        }
        sample.c5Speed = 8363.0;
        sample.loop = ir::LoopMode::Forward;
        sample.loopStart = 0;
        sample.loopEnd = static_cast<std::uint32_t>(frames);
        module.song.samples.push_back(sample);

        ir::Instrument instrument = base;
        instrument.subs.front().sampleIndex =
            static_cast<int>(module.song.samples.size()) - 1;
        module.song.instruments.push_back(instrument);
    }
    return songFromModule(std::move(module));
}

// Index of the embedded sample the notes of a song play first.
int firstEmbeddedIndex(const SongIR& song) {
    for (const Track& track : song.tracks) {
        for (const Note& note : track.notes) {
            if (const auto path = midi2spc::parseEmbeddedPath(note.bundled_sample_path)) {
                return path->sample;
            }
        }
    }
    return -1;
}

// Points every note that plays `sample` at block `block` of it, as a 9xx
// offset would.
void offsetNotesOf(SongIR& song, int sample, int block) {
    for (Track& track : song.tracks) {
        for (Note& note : track.notes) {
            if (const auto path = midi2spc::parseEmbeddedPath(note.bundled_sample_path);
                path && path->sample == sample) {
                note.bundled_sample_path =
                    midi2spc::formatEmbeddedPath(sample, block, path->cents);
            }
        }
    }
}

} // namespace

TEST_CASE("Slicing a tracker song keeps its samples and clips its bar boundaries",
          "[tracker][preview]") {
    SongIR song = multiSampleSong(1, 4'096);
    const std::int64_t duration = song.duration_ticks;
    song.bar_boundaries = {0, duration / 4, duration / 2, duration * 3 / 4};
    song.loop_start_tick = duration / 8;

    const SongIR middle = midi2spc::SongSplitter::slice(
        song,
        {duration / 4, duration * 3 / 4, 0.0, 0.0, 0, 0}
    );
    CHECK(middle.source_format == song.source_format);
    CHECK(middle.embedded_samples.size() == song.embedded_samples.size());
    CHECK(middle.bar_boundaries ==
          std::vector<std::int64_t>{0, duration / 4});
    CHECK(middle.loop_start_tick == -1);

    const SongIR whole = midi2spc::SongSplitter::slice(
        song,
        {0, duration, 0.0, 0.0, 0, 0}
    );
    CHECK(whole.loop_start_tick == duration / 8);
}

TEST_CASE("Lowering an embedded sample keeps its length and remaps its block offsets",
          "[tracker][preview]") {
    SongIR song = multiSampleSong(1, 4'096);
    const int sample = firstEmbeddedIndex(song);
    REQUIRE(sample >= 0);
    offsetNotesOf(song, sample, 40);
    const midi2spc::EmbeddedSample before =
        song.embedded_samples[static_cast<std::size_t>(sample)];

    SongIR fitted = song;
    const std::size_t remaining =
        midi2spc::fitEmbeddedSamplesToBudget(fitted, 0, 4'000);
    const midi2spc::EmbeddedSample& after =
        fitted.embedded_samples[static_cast<std::size_t>(sample)];

    CHECK(after.sampleRate == 4'000);
    CHECK(remaining == midi2spc::BrrEncoder::encodedBytes(after.pcm.size()));
    const double beforeSeconds =
        static_cast<double>(before.pcm.size()) / before.sampleRate;
    const double afterSeconds =
        static_cast<double>(after.pcm.size()) / after.sampleRate;
    CHECK(std::abs(afterSeconds - beforeSeconds) < 0.02 * beforeSeconds);

    bool sawOffset = false;
    for (const Track& track : fitted.tracks) {
        for (const Note& note : track.notes) {
            const auto path = midi2spc::parseEmbeddedPath(note.bundled_sample_path);
            if (!path || path->sample != sample) {
                continue;
            }
            sawOffset = true;
            CHECK(path->block >= 0);
            CHECK(static_cast<std::size_t>(path->block) * 16 < after.pcm.size());
        }
    }
    CHECK(sawOffset);
    // The original song keeps its own rate.
    CHECK(song.embedded_samples[static_cast<std::size_t>(sample)].sampleRate ==
          before.sampleRate);
}

TEST_CASE("A 9xx offset block of a tracker sample is stored with filter 0",
          "[tracker][brr]") {
    SongIR song = multiSampleSong(1, 4'096);
    const midi2spc::EmbeddedSample& stored = song.embedded_samples.front();
    midi2spc::PcmSample pcm;
    pcm.samples = stored.pcm;
    pcm.loop = stored.loop;
    pcm.loopStartSample = static_cast<int>(stored.loopStart);
    const std::vector<std::uint8_t> plain =
        midi2spc::BrrEncoder::encode(pcm).bytes;

    // Pick a block whose prediction filter the flag changes, so finding the
    // key-on encoding in ARAM shows the flag was applied.
    int block = -1;
    std::vector<std::uint8_t> keyOn;
    for (int candidate = 1; candidate < 40 && block < 0; ++candidate) {
        std::vector<std::uint8_t> bytes =
            midi2spc::BrrEncoder::encode(pcm, -1, {candidate}).bytes;
        if (bytes != plain) {
            block = candidate;
            keyOn = std::move(bytes);
        }
    }
    REQUIRE(block > 0);

    offsetNotesOf(song, 0, block);
    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(song, OptimizerConfig{});
    REQUIRE(result.spc.validSpcImage);
    const auto aramBegin =
        result.spc.data.begin() + static_cast<std::ptrdiff_t>(kAramStart);
    const auto found = std::search(
        aramBegin,
        aramBegin + static_cast<std::ptrdiff_t>(kAramSize),
        keyOn.begin(),
        keyOn.end()
    );
    CHECK(found != aramBegin + static_cast<std::ptrdiff_t>(kAramSize));
}

TEST_CASE("Placeholder BRR replaces embedded samples and tolerates block offsets",
          "[tracker][preview]") {
    SongIR song = multiSampleSong(2, 4'096);
    for (int sample = 0;
         sample < static_cast<int>(song.embedded_samples.size());
         ++sample) {
        offsetNotesOf(song, sample, 40);
    }

    OptimizerConfig full;
    const midi2spc::CompilationResult baseline =
        midi2spc::Compiler().compile(song, full);
    REQUIRE(baseline.spc.validSpcImage);

    OptimizerConfig placeholder;
    placeholder.useUniversalPlaceholderBrr = true;
    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(song, placeholder);
    REQUIRE(result.spc.validSpcImage);
    requireValidSpc(result.spc.data);
    CHECK(result.spc.aramBudget.brr_sample_pool < 1'024);
    CHECK(baseline.spc.aramBudget.brr_sample_pool >
          4 * result.spc.aramBudget.brr_sample_pool);
}

TEST_CASE("Oversized tracker preview pieces lower their samples and fit ARAM",
          "[tracker][preview]") {
    const SongIR song = multiSampleSong(3, 60'000);
    REQUIRE(midi2spc::referencedEmbeddedBrrBytes(song) > 64'000);

    // Maximum lets the pieces lower their samples; the default 8 kHz floor
    // would split them instead, since these samples are already near 8 kHz.
    OptimizerConfig config;
    config.trackerSampleDownsampling = midi2spc::TrackerSampleDownsampling::Maximum;
    const std::vector<midi2spc::PreviewSegment> segments =
        midi2spc::compilePreviewSegments(
            song,
            0,
            song.duration_ticks,
            config,
            std::make_shared<const midi2spc::SampleBank>()
        );
    REQUIRE(!segments.empty());
    CHECK(segments.front().startTick == 0);
    CHECK(segments.back().endTick == song.duration_ticks);
    bool anyFitted = false;
    for (std::size_t index = 0; index < segments.size(); ++index) {
        const midi2spc::PreviewSegment& segment = segments[index];
        requireValidSpc(segment.spc);
        anyFitted = anyFitted || segment.fittedSamples;
        // Each piece renders its window plus a margin on both sides, and the
        // windows meet end to start.
        CHECK(segment.renderStartTick <= segment.startTick);
        CHECK(segment.renderEndTick >= segment.endTick);
        if (index + 1 < segments.size()) {
            CHECK(segment.endTick == segments[index + 1].startTick);
        }
    }
    CHECK(anyFitted);
}

TEST_CASE("Off never lowers a preview piece's samples; it splits instead",
          "[tracker][preview]") {
    const SongIR song = multiSampleSong(3, 60'000);
    OptimizerConfig config;
    config.trackerSampleDownsampling = midi2spc::TrackerSampleDownsampling::Off;
    const std::vector<midi2spc::PreviewSegment> segments =
        midi2spc::compilePreviewSegments(
            song,
            0,
            song.duration_ticks,
            config,
            std::make_shared<const midi2spc::SampleBank>()
        );
    REQUIRE(!segments.empty());
    for (const midi2spc::PreviewSegment& segment : segments) {
        CHECK_FALSE(segment.fittedSamples);
    }
}

TEST_CASE("A preview piece keeps only its own window of the overlapping render",
          "[tracker][preview]") {
    midi2spc::PreviewSegment piece;
    piece.startSeconds = 2.0;
    piece.endSeconds = 5.0;
    piece.renderStartSeconds = 1.0;
    piece.renderEndSeconds = 6.0;
    const midi2spc::PreviewKeepWindow window =
        midi2spc::previewKeepWindow(piece, 32'000);
    CHECK(window.offsetFrames == 32'000);
    CHECK(window.frames == 96'000);

    // A window that starts at the render start keeps from the first frame.
    piece.renderStartSeconds = piece.startSeconds;
    CHECK(midi2spc::previewKeepWindow(piece, 32'000).offsetFrames == 0);
}

TEST_CASE("A tracker window restates the pitch and level of a note sounding across its start",
          "[tracker][split]") {
    // Pitch bend and level are controller events, and a window drops the ones
    // before its start. A tracker window restates them at tick 0 for a note
    // that is still sounding there, and a MIDI window does not need to.
    midi2spc::SongIR song;
    song.source_format = midi2spc::ir::SourceFormat::Xm;
    song.duration_ticks = 200;
    midi2spc::Track track;
    track.index = 0;
    track.notes.push_back({0, 200, 60, 100, 0, 0});
    song.tracks.push_back(track);
    midi2spc::ControllerEvent bend;
    bend.track = 0;
    bend.tick = 10;
    bend.controller = 128;  // the pitch-bend controller IrLowering writes
    bend.value = 300;
    bend.pitchBend = true;
    midi2spc::ControllerEvent level;
    level.track = 0;
    level.tick = 20;
    level.controller = midi2spc::kTrackerStereoController;
    level.value = 42 * 256 + 64;
    song.controller_events = {bend, level};

    midi2spc::SongSplitRange range;
    range.startTick = 50;
    range.endTick = 100;
    const midi2spc::SongIR sliced = midi2spc::SongSplitter::slice(song, range);
    bool bendRestated = false;
    bool levelRestated = false;
    for (const midi2spc::ControllerEvent& event : sliced.controller_events) {
        if (event.tick != 0) {
            continue;
        }
        bendRestated = bendRestated || (event.pitchBend && event.value == 300);
        levelRestated = levelRestated || event.controller == midi2spc::kTrackerStereoController;
    }
    CHECK(bendRestated);
    CHECK(levelRestated);

    song.source_format = midi2spc::ir::SourceFormat::Midi;
    const midi2spc::SongIR midiSlice = midi2spc::SongSplitter::slice(song, range);
    CHECK(midiSlice.controller_events.empty());
}

TEST_CASE("A song without notes is one silent preview segment of its full length",
          "[tracker][preview]") {
    const SongIR song = songFromModule(
        makeModule(ir::SourceFormat::It, 1, {makePattern(8, 1)}, {0}));
    const std::vector<midi2spc::PreviewSegment> segments =
        midi2spc::compilePreviewSegments(
            song,
            0,
            song.duration_ticks,
            OptimizerConfig{},
            std::make_shared<const midi2spc::SampleBank>()
        );
    REQUIRE(segments.size() == 1);
    CHECK(segments.front().silent);
    CHECK(segments.front().spc.empty());
    const midi2spc::PreviewKeepWindow window =
        midi2spc::previewKeepWindow(segments.front(), 32'000);
    const double seconds =
        segments.front().endSeconds - segments.front().startSeconds;
    CHECK(window.offsetFrames == 0);
    CHECK(window.frames == static_cast<std::size_t>(std::llround(seconds * 32'000)));
}

