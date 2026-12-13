#include "midi2spc/IrLowering.h"
#include "midi2spc/TrackerSamplePipeline.h"
#include "midi2spc/TrackerUnroller.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

namespace {

using midi2spc::tracker::Cell;
using midi2spc::tracker::Pattern;
using midi2spc::tracker::TrackerModule;
using midi2spc::tracker::UnrolledTracker;
namespace ir = midi2spc::ir;

// Module with one instrument on sample 0. Every key plays that sample at its
// own pitch. The sample is long enough that it never ends during a test.
TrackerModule makeModule(
    ir::SourceFormat format,
    int channels,
    std::vector<Pattern> patterns,
    std::vector<int> orders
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
    sample.pcm.assign(1'000'000, 1000);
    sample.c5Speed = 8363.0;
    sample.isOneShot = true;
    module.song.samples.push_back(sample);
    return module;
}

Pattern makePattern(int rows, int channels) {
    Pattern pattern;
    pattern.rows = rows;
    pattern.cells.assign(
        static_cast<std::size_t>(rows) * channels,
        Cell{}
    );
    return pattern;
}

Cell& cellAt(Pattern& pattern, int channels, int row, int channel) {
    return pattern.cells[static_cast<std::size_t>(row) * channels + channel];
}

// Cell that starts a note (libxmp codes: MIDI key + 1) on instrument 1.
Cell noteCell(int midiKey = 60) {
    Cell cell;
    cell.note = static_cast<std::uint8_t>(midiKey + 1);
    cell.instrument = 1;
    return cell;
}

std::vector<const ir::Event*> eventsOf(
    const ir::Song& song,
    ir::EventKind kind
) {
    std::vector<const ir::Event*> out;
    for (const ir::Event& event : song.events) {
        if (event.kind == kind) {
            out.push_back(&event);
        }
    }
    return out;
}

UnrolledTracker unroll(const TrackerModule& module) {
    return midi2spc::tracker::unrollTracker(module);
}

} // namespace

TEST_CASE("Unroller keeps the tick length exact across speed changes", "[tracker][unroller]") {
    Pattern pattern = makePattern(3, 1);
    cellAt(pattern, 1, 0, 0).effect = 0x0F;      // F03: speed 3
    cellAt(pattern, 1, 0, 0).effectParam = 0x03;
    cellAt(pattern, 1, 2, 0).effect = 0x0F;      // F06: speed 6 again
    cellAt(pattern, 1, 2, 0).effectParam = 0x06;
    const TrackerModule module = makeModule(
        ir::SourceFormat::Mod, 1, {pattern}, {0});

    const UnrolledTracker unrolled = unroll(module);

    // Rows: 3 ticks, 3 ticks, 6 ticks. Speed never changes the tempo.
    CHECK(unrolled.song.durationTicks == 12);
    CHECK(unrolled.song.tempo.size() == 1);
    CHECK(unrolled.song.tempo.front().bpm == Catch::Approx(125.0));
    CHECK(unrolled.song.loopStartTick == -1);
}

TEST_CASE("Unroller takes tempo changes at their tick", "[tracker][unroller]") {
    Pattern pattern = makePattern(3, 1);
    cellAt(pattern, 1, 1, 0).effect = 0x0F;      // F90: 144 BPM from row 1
    cellAt(pattern, 1, 1, 0).effectParam = 0x90;
    const TrackerModule module = makeModule(
        ir::SourceFormat::Mod, 1, {pattern}, {0});

    const UnrolledTracker unrolled = unroll(module);

    REQUIRE(unrolled.song.tempo.size() == 2);
    CHECK(unrolled.song.tempo[1].tick == 6);
    CHECK(unrolled.song.tempo[1].bpm == Catch::Approx(144.0));
    CHECK(unrolled.song.durationTicks == 18);
}

TEST_CASE("Unroller detects the natural loop of a song", "[tracker][unroller]") {
    Pattern pattern = makePattern(4, 1);
    cellAt(pattern, 1, 0, 0) = noteCell();
    cellAt(pattern, 1, 3, 0).effect = 0x0B;      // B00: jump back to the start
    const TrackerModule module = makeModule(
        ir::SourceFormat::Mod, 1, {pattern}, {0});

    const UnrolledTracker unrolled = unroll(module);

    CHECK(unrolled.stats.loopDetected);
    CHECK(unrolled.song.loopStartTick == 0);
    CHECK(unrolled.song.durationTicks == 24);
}

TEST_CASE("Pattern break and pattern jump move to the target order", "[tracker][unroller]") {
    Pattern first = makePattern(4, 1);
    cellAt(first, 1, 1, 0).effect = 0x0D;        // D02: break to row 2
    cellAt(first, 1, 1, 0).effectParam = 0x02;
    Pattern second = makePattern(4, 1);
    cellAt(second, 1, 2, 0) = noteCell(64);
    const TrackerModule module = makeModule(
        ir::SourceFormat::Mod, 1, {first, second}, {0, 1});

    const UnrolledTracker unrolled = unroll(module);

    // Rows 0 and 1 of the first pattern take 12 ticks; the second pattern's
    // row 2 starts there.
    const auto starts = eventsOf(unrolled.song, ir::EventKind::NoteOn);
    REQUIRE(starts.size() == 1);
    CHECK(starts.front()->tick == 12);
    CHECK(unrolled.song.durationTicks == 24);
}

TEST_CASE("Pattern loop E6x repeats the section its count", "[tracker][unroller]") {
    Pattern pattern = makePattern(4, 1);
    cellAt(pattern, 1, 0, 0).effect = 0x0E;      // E60: loop start
    cellAt(pattern, 1, 0, 0).effectParam = 0x60;
    cellAt(pattern, 1, 2, 0).effect = 0x0E;      // E61: one repeat
    cellAt(pattern, 1, 2, 0).effectParam = 0x61;
    const TrackerModule module = makeModule(
        ir::SourceFormat::Mod, 1, {pattern}, {0});

    const UnrolledTracker unrolled = unroll(module);

    // Rows 0-2, then rows 0-2 again, then row 3: seven rows of six ticks.
    CHECK(unrolled.song.durationTicks == 42);
    CHECK_FALSE(unrolled.stats.loopDetected);
}

TEST_CASE("Arpeggio emits per-tick pitch offsets", "[tracker][unroller]") {
    Pattern pattern = makePattern(1, 1);
    cellAt(pattern, 1, 0, 0) = noteCell();
    cellAt(pattern, 1, 0, 0).effect = 0x00;      // 037: +3, +7 semitones
    cellAt(pattern, 1, 0, 0).effectParam = 0x37;
    const TrackerModule module = makeModule(
        ir::SourceFormat::Mod, 1, {pattern}, {0});

    const UnrolledTracker unrolled = unroll(module);

    const auto pitches = eventsOf(unrolled.song, ir::EventKind::Pitch);
    REQUIRE(pitches.size() == 5);
    CHECK(pitches[0]->tick == 1);
    CHECK(pitches[0]->value == 300);
    CHECK(pitches[1]->value == 700);
    CHECK(pitches[2]->value == 0);
    CHECK(pitches[3]->value == 300);
    CHECK(pitches[4]->value == 700);
}

TEST_CASE("Portamento is exact in cents for Amiga and linear periods", "[tracker][unroller]") {
    Pattern amiga = makePattern(1, 1);
    cellAt(amiga, 1, 0, 0) = noteCell();
    cellAt(amiga, 1, 0, 0).effect = 0x01;        // 010: 16 period units per tick
    cellAt(amiga, 1, 0, 0).effectParam = 0x10;
    const UnrolledTracker amigaRun = unroll(
        makeModule(ir::SourceFormat::Mod, 1, {amiga}, {0}));
    const auto amigaPitch = eventsOf(amigaRun.song, ir::EventKind::Pitch);
    REQUIRE(!amigaPitch.empty());
    // 428 -> 412 at C-4: 1200 * log2(428 / 412), about 66 cents.
    CHECK(amigaPitch.front()->value == Catch::Approx(66).margin(1));

    Pattern linear = makePattern(1, 1);
    cellAt(linear, 1, 0, 0) = noteCell();
    cellAt(linear, 1, 0, 0).effect = 0x01;
    cellAt(linear, 1, 0, 0).effectParam = 0x10;
    const UnrolledTracker linearRun = unroll(
        makeModule(ir::SourceFormat::Xm, 1, {linear}, {0}));
    const auto linearPitch = eventsOf(linearRun.song, ir::EventKind::Pitch);
    REQUIRE(linearPitch.size() >= 2);
    // Linear: 16 units per semitone, so 16 units is exactly 100 cents.
    CHECK(linearPitch[0]->tick == 1);
    CHECK(linearPitch[0]->value == 100);
    CHECK(linearPitch[1]->value == 200);
}

TEST_CASE("A tone portamento slides only on the rows that carry it", "[tracker][unroller]") {
    // Row 1's 3xx moves 32 linear units per tick towards the note an octave up,
    // which is 192 units, so it stops after five ticks. Row 2 has no 3xx, so
    // the pitch holds from tick 12 on, as libxmp holds it.
    Pattern pattern = makePattern(3, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    cellAt(pattern, 1, 1, 0) = noteCell(72);
    cellAt(pattern, 1, 1, 0).effect = 0x03;
    cellAt(pattern, 1, 1, 0).effectParam = 0x20;
    const UnrolledTracker unrolled = unroll(
        makeModule(ir::SourceFormat::Xm, 1, {pattern}, {0}));
    const auto pitches = eventsOf(unrolled.song, ir::EventKind::Pitch);
    REQUIRE(!pitches.empty());
    for (const ir::Event* pitch : pitches) {
        CHECK(pitch->tick < 12);
    }
    // Five steps of 32 units is 160 units, 10 semitones, or 1000 cents.
    CHECK(pitches.back()->value == 1000);
}

TEST_CASE("An order list with no playable pattern plays nothing and says so", "[tracker][unroller]") {
    Pattern pattern = makePattern(2, 1);
    cellAt(pattern, 1, 0, 0) = noteCell();
    const UnrolledTracker empty = unroll(
        makeModule(ir::SourceFormat::It, 1, {pattern}, {0xFF}));
    CHECK(empty.stats.noPlayableOrder);
    CHECK(empty.stats.rowsPlayed == 0);
    CHECK(eventsOf(empty.song, ir::EventKind::NoteOn).empty());

    const UnrolledTracker played = unroll(
        makeModule(ir::SourceFormat::It, 1, {pattern}, {0}));
    CHECK(!played.stats.noPlayableOrder);
}

TEST_CASE("Set finetune (E5x) shifts the sounding note by its change", "[tracker][unroller]") {
    // Finetune is a signed nibble in 1/128 semitone steps (libxmp):
    // 0x4 -> +64 = +0.5 semitone = +50 cents; 0xC -> -64 = -50 cents.
    Pattern pattern = makePattern(3, 1);
    cellAt(pattern, 1, 0, 0) = noteCell();
    cellAt(pattern, 1, 1, 0).effect = 0x0E;
    cellAt(pattern, 1, 1, 0).effectParam = 0x54;
    cellAt(pattern, 1, 2, 0).effect = 0x0E;
    cellAt(pattern, 1, 2, 0).effectParam = 0x5C;
    const UnrolledTracker unrolled = unroll(
        makeModule(ir::SourceFormat::Mod, 1, {pattern}, {0}));
    const auto pitch = eventsOf(unrolled.song, ir::EventKind::Pitch);
    REQUIRE(!pitch.empty());
    CHECK(unrolled.stats.unsupportedEffects.count(0x105) == 0);
    CHECK(pitch.front()->value == Catch::Approx(50).margin(1));
    CHECK(pitch.back()->value == Catch::Approx(-50).margin(1));
}

TEST_CASE("Volume slide and note cut shape the volume events", "[tracker][unroller]") {
    Pattern pattern = makePattern(1, 1);
    cellAt(pattern, 1, 0, 0) = noteCell();
    cellAt(pattern, 1, 0, 0).effect = 0x0A;      // A02: volume down 2 per tick
    cellAt(pattern, 1, 0, 0).effectParam = 0x02;
    const UnrolledTracker unrolled = unroll(
        makeModule(ir::SourceFormat::Mod, 1, {pattern}, {0}));

    const auto volumes = eventsOf(unrolled.song, ir::EventKind::Volume);
    REQUIRE(volumes.size() == 5);
    // Volume 62, 60, 58, 56, 54 of 64, on CC7 (0..127).
    CHECK(volumes.front()->value == 123);
    CHECK(volumes.back()->value == 107);
    CHECK(unrolled.song.events.front().velocity == 127);
}

TEST_CASE("Note delay and retrigger place note starts on their ticks", "[tracker][unroller]") {
    Pattern delayed = makePattern(1, 1);
    cellAt(delayed, 1, 0, 0) = noteCell();
    cellAt(delayed, 1, 0, 0).effect = 0x0E;      // ED2: start at tick 2
    cellAt(delayed, 1, 0, 0).effectParam = 0xD2;
    const UnrolledTracker delayedRun = unroll(
        makeModule(ir::SourceFormat::Mod, 1, {delayed}, {0}));
    const auto delayedStarts = eventsOf(delayedRun.song, ir::EventKind::NoteOn);
    REQUIRE(delayedStarts.size() == 1);
    CHECK(delayedStarts.front()->tick == 2);

    Pattern retrig = makePattern(1, 1);
    cellAt(retrig, 1, 0, 0) = noteCell();
    cellAt(retrig, 1, 0, 0).effect = 0x0E;       // E93: retrigger every 3 ticks
    cellAt(retrig, 1, 0, 0).effectParam = 0x93;
    const UnrolledTracker retrigRun = unroll(
        makeModule(ir::SourceFormat::Mod, 1, {retrig}, {0}));
    const auto retrigStarts = eventsOf(retrigRun.song, ir::EventKind::NoteOn);
    REQUIRE(retrigStarts.size() == 2);
    CHECK(retrigStarts[0]->tick == 0);
    CHECK(retrigStarts[1]->tick == 3);
    const auto cuts = eventsOf(retrigRun.song, ir::EventKind::NoteCut);
    REQUIRE(cuts.size() == 1);
    CHECK(cuts.front()->tick == 3);
}

TEST_CASE("Sample offset (9xx) reaches the NoteOn and the usage", "[tracker][unroller]") {
    Pattern pattern = makePattern(1, 1);
    cellAt(pattern, 1, 0, 0) = noteCell();
    cellAt(pattern, 1, 0, 0).effect = 0x09;      // 904: start 4 * 256 frames in
    cellAt(pattern, 1, 0, 0).effectParam = 0x04;
    const UnrolledTracker unrolled = unroll(
        makeModule(ir::SourceFormat::Mod, 1, {pattern}, {0}));

    const auto starts = eventsOf(unrolled.song, ir::EventKind::NoteOn);
    REQUIRE(starts.size() == 1);
    CHECK(starts.front()->sampleOffsetFrames == 1024);
    CHECK(unrolled.usage.offsets.count({0, 4}) == 1);
}

TEST_CASE("NNA Continue leaves the old note as a tail on its own channel", "[tracker][unroller]") {
    TrackerModule module = makeModule(
        ir::SourceFormat::It, 1,
        {[] {
            Pattern pattern = makePattern(2, 1);
            cellAt(pattern, 1, 0, 0) = noteCell(60);
            cellAt(pattern, 1, 1, 0) = noteCell(64);
            return pattern;
        }()},
        {0});
    module.song.instruments[0].subs[0].voice.newNoteAction =
        ir::NewNoteAction::Continue;

    const UnrolledTracker unrolled = unroll(module);

    const auto starts = eventsOf(unrolled.song, ir::EventKind::NoteOn);
    REQUIRE(starts.size() == 2);
    CHECK((starts[0]->flags & ir::kEventNnaTail) != 0);
    CHECK((starts[1]->flags & ir::kEventNnaTail) == 0);
    CHECK(starts[0]->channel != starts[1]->channel);
    CHECK(unrolled.song.channels[starts[0]->channel].nnaTail);
    CHECK(eventsOf(unrolled.song, ir::EventKind::NoteCut).empty());

    const auto plan = midi2spc::tracker::buildTrackerSamplePlan(module, unrolled.usage);
    const ir::Song& song = unrolled.song;
    const midi2spc::SongIR lowered = ir::toSongIR(song, plan);
    bool sawTail = false;
    for (const midi2spc::Track& track : lowered.tracks) {
        for (const midi2spc::Note& note : track.notes) {
            sawTail = sawTail || note.is_nna_tail;
        }
    }
    CHECK(sawTail);
}

TEST_CASE("NNA Cut stops the old note and its channel is reused", "[tracker][unroller]") {
    TrackerModule module = makeModule(
        ir::SourceFormat::It, 1,
        {[] {
            Pattern pattern = makePattern(2, 1);
            cellAt(pattern, 1, 0, 0) = noteCell(60);
            cellAt(pattern, 1, 1, 0) = noteCell(64);
            return pattern;
        }()},
        {0});
    module.song.instruments[0].subs[0].voice.newNoteAction =
        ir::NewNoteAction::Cut;

    const UnrolledTracker unrolled = unroll(module);

    const auto starts = eventsOf(unrolled.song, ir::EventKind::NoteOn);
    const auto cuts = eventsOf(unrolled.song, ir::EventKind::NoteCut);
    REQUIRE(starts.size() == 2);
    REQUIRE(cuts.size() == 1);
    CHECK(cuts.front()->tick == 6);
    CHECK(cuts.front()->channel == starts.front()->channel);
    CHECK(starts[1]->channel == starts[0]->channel);
    CHECK(unrolled.song.channels.size() == 1);
}

TEST_CASE("Fadeout after key-off ends the note, and NNA Fade lowers its release", "[tracker][unroller]") {
    TrackerModule module = makeModule(
        ir::SourceFormat::It, 1,
        {[] {
            Pattern pattern = makePattern(4, 1);
            cellAt(pattern, 1, 0, 0) = noteCell(60);
            cellAt(pattern, 1, 1, 0).note = 0x81;   // key-off at tick 6
            return pattern;
        }()},
        {0});
    // libxmp's fadeout is in 1/65536 per tick; 4096 empties the note in 16 ticks.
    module.song.instruments[0].fadeout = 4096;

    const UnrolledTracker unrolled = unroll(module);

    const auto offs = eventsOf(unrolled.song, ir::EventKind::NoteOff);
    REQUIRE(offs.size() == 1);
    CHECK(offs.front()->tick == 6);
    const auto cuts = eventsOf(unrolled.song, ir::EventKind::NoteCut);
    REQUIRE(cuts.size() == 1);
    CHECK(cuts.front()->tick == 21);
    const auto releasePlan = midi2spc::tracker::buildTrackerSamplePlan(module, unrolled.usage);
    const midi2spc::SongIR released = ir::toSongIR(unrolled.song, releasePlan);
    REQUIRE(released.tracks[0].notes.size() == 1);
    // The key-off fades the note at the instrument's rate.
    CHECK(released.tracks[0].notes[0].release_gain == 16);
    CHECK(released.tracks[0].notes[0].duration_ticks == 6);

    TrackerModule faded = makeModule(
        ir::SourceFormat::It, 1,
        {[] {
            Pattern pattern = makePattern(2, 1);
            cellAt(pattern, 1, 0, 0) = noteCell(60);
            cellAt(pattern, 1, 1, 0).note = 0x83;   // ^^^ fade
            return pattern;
        }()},
        {0});
    faded.song.instruments[0].fadeout = 4096;
    const UnrolledTracker fadedRun = unroll(faded);
    const auto plan = midi2spc::tracker::buildTrackerSamplePlan(faded, fadedRun.usage);
    const midi2spc::SongIR lowered = ir::toSongIR(fadedRun.song, plan);
    REQUIRE(lowered.tracks.size() == 1);
    REQUIRE(lowered.tracks[0].notes.size() == 1);
    // 4096 / 256 = 16 units of 1/256 per tick.
    CHECK(lowered.tracks[0].notes[0].release_gain == 16);
    CHECK(lowered.tracks[0].notes[0].duration_ticks == 6);
}

TEST_CASE("One-shot samples end when playback reaches their last frame", "[tracker][unroller]") {
    Pattern pattern = makePattern(2, 1);
    cellAt(pattern, 1, 0, 0) = noteCell();
    TrackerModule module = makeModule(
        ir::SourceFormat::Mod, 1, {pattern}, {0});
    // 1000 frames at 8363 Hz last about six 20 ms ticks at 125 BPM.
    module.song.samples[0].pcm.assign(1000, 1000);

    const UnrolledTracker unrolled = unroll(module);

    const auto cuts = eventsOf(unrolled.song, ir::EventKind::NoteCut);
    REQUIRE(cuts.size() == 1);
    CHECK(cuts.front()->tick == 5);
}

TEST_CASE("Lowering keeps wide pitch slides and maps controllers", "[tracker][unroller]") {
    Pattern pattern = makePattern(1, 1);
    cellAt(pattern, 1, 0, 0) = noteCell();
    cellAt(pattern, 1, 0, 0).effect = 0x01;      // 0xFF: a slide of more than an octave
    cellAt(pattern, 1, 0, 0).effectParam = 0xFF;
    const TrackerModule module = makeModule(
        ir::SourceFormat::Mod, 1, {pattern}, {0});
    const UnrolledTracker unrolled = unroll(module);
    const auto plan = midi2spc::tracker::buildTrackerSamplePlan(module, unrolled.usage);

    const midi2spc::SongIR lowered = ir::toSongIR(unrolled.song, plan);

    CHECK(lowered.source_format == ir::SourceFormat::Mod);
    CHECK(lowered.embedded_samples.size() == plan.entries.size());
    std::int64_t widest = 0;
    for (const midi2spc::ControllerEvent& controller : lowered.controller_events) {
        if (controller.pitchBend) {
            widest = std::max<std::int64_t>(widest, std::llabs(controller.value));
        }
    }
    // More than one octave (12 semitones at 256 units each) is kept.
    CHECK(widest > 12 * 256);
    REQUIRE(lowered.tracks.size() == 1);
    REQUIRE(lowered.tracks[0].notes.size() == 1);
    CHECK(lowered.tracks[0].notes[0].bundled_sample_path.rfind("embedded:", 0) == 0);
}

TEST_CASE("IT key-off leaves the sustain loop so the envelope ends the note", "[tracker][unroller]") {
    Pattern pattern = makePattern(3, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    cellAt(pattern, 1, 1, 0).note = 0x81;        // key-off at tick 6
    TrackerModule module = makeModule(
        ir::SourceFormat::It, 1, {pattern}, {0});
    ir::Envelope& envelope = module.song.instruments[0].volumeEnvelope;
    envelope.enabled = true;
    envelope.sustain = true;
    envelope.sustainStart = 0;
    envelope.sustainEnd = 0;
    envelope.points = {{0, 64}, {4, 0}};

    const UnrolledTracker unrolled = unroll(module);

    // Held at the sustain point until key-off, then the envelope runs its four
    // ticks to zero.
    const auto cuts = eventsOf(unrolled.song, ir::EventKind::NoteCut);
    REQUIRE(cuts.size() == 1);
    CHECK(cuts.front()->tick == 9);
}

TEST_CASE("Vibrato swings the pitch within its depth", "[tracker][unroller]") {
    // The vibrato effect on every row keeps the LFO running for eight rows
    // (48 ticks), which covers more than one full sine cycle at rate 4.
    Pattern pattern = makePattern(8, 1);
    for (int row = 0; row < 8; ++row) {
        cellAt(pattern, 1, row, 0).effect = 0x04;   // 4 4 1: rate 4, depth 4 << 2
        cellAt(pattern, 1, row, 0).effectParam = 0x44;
    }
    cellAt(pattern, 1, 0, 0).note = 61;
    cellAt(pattern, 1, 0, 0).instrument = 1;
    const UnrolledTracker unrolled = unroll(
        makeModule(ir::SourceFormat::Mod, 1, {pattern}, {0}));

    const auto pitches = eventsOf(unrolled.song, ir::EventKind::Pitch);
    REQUIRE(!pitches.empty());
    int lowest = 0;
    int highest = 0;
    for (const ir::Event* pitch : pitches) {
        lowest = std::min(lowest, pitch->value);
        highest = std::max(highest, pitch->value);
    }
    // Depth 16 moves the period by at most 255 * 16 / 512 = 7 units at 428:
    // about 28 cents either way, and it swings both ways.
    CHECK(lowest < -10);
    CHECK(highest > 10);
    CHECK(highest <= 30);
    CHECK(lowest >= -30);
}

TEST_CASE("Instrument auto-vibrato swings the pitch every tick, as libxmp does", "[tracker][unroller]") {
    // Rate 62 is libxmp's (62 + 2) >> 2 = 16 per tick: a sine cycle every four
    // ticks. Depth 15 moves the period by 255 * 15 / 4096 = 0.93 units, which
    // is about 5.8 cents on a linear module. Tick 1 is the sine peak, so the
    // period rises and the pitch falls.
    TrackerModule module = makeModule(ir::SourceFormat::Xm, 1, {makePattern(6, 1)}, {0});
    module.song.instruments[0].subs[0].vibrato = ir::AutoVibrato{0, 15, 62, 0};
    Pattern& pattern = module.patterns[0];
    cellAt(pattern, 1, 0, 0) = noteCell(60);

    const UnrolledTracker unrolled = unroll(module);
    const auto pitches = eventsOf(unrolled.song, ir::EventKind::Pitch);
    REQUIRE(pitches.size() >= 4);
    int lowest = 0;
    int highest = 0;
    for (const ir::Event* pitch : pitches) {
        lowest = std::min(lowest, pitch->value);
        highest = std::max(highest, pitch->value);
    }
    CHECK(lowest <= -5);
    CHECK(highest >= 5);
    CHECK(lowest >= -6);
    CHECK(highest <= 6);
}

TEST_CASE("Live voices are capped by cutting the oldest tail", "[tracker][unroller]") {
    // Every row starts a note with NNA Continue, so each one leaves a tail
    // that never ends on its own.
    Pattern pattern = makePattern(300, 1);
    for (int row = 0; row < 300; ++row) {
        cellAt(pattern, 1, row, 0) = noteCell(60);
    }
    TrackerModule module = makeModule(
        ir::SourceFormat::It, 1, {pattern}, {0});
    module.song.instruments[0].subs[0].voice.newNoteAction =
        ir::NewNoteAction::Continue;

    const UnrolledTracker unrolled = unroll(module);

    CHECK(unrolled.song.channels.size() <= 256);
    CHECK(eventsOf(unrolled.song, ir::EventKind::NoteCut).size() >= 40);
}

TEST_CASE("An instrument number without a note resets the channel volume", "[tracker][unroller]") {
    // Row 0 slides the volume down to silence. Row 1 has only an instrument
    // number, which libxmp treats as a volume reset to the sample's default
    // (64, which is 127 on the event scale). The sample keeps playing.
    Pattern pattern = makePattern(2, 1);
    cellAt(pattern, 1, 0, 0) = noteCell(60);
    cellAt(pattern, 1, 0, 0).effect = 0x0A;        // Axy: volume slide
    cellAt(pattern, 1, 0, 0).effectParam = 0x0F;   // down 15 per tick
    cellAt(pattern, 1, 1, 0).instrument = 1;

    const UnrolledTracker unrolled =
        unroll(makeModule(ir::SourceFormat::Mod, 1, {pattern}, {0}));

    bool reset = false;
    for (const ir::Event* event : eventsOf(unrolled.song, ir::EventKind::Volume)) {
        if (event->tick == 6) {
            reset = event->value == 127;
        }
    }
    CHECK(reset);
    CHECK(eventsOf(unrolled.song, ir::EventKind::NoteOff).empty());
    CHECK(eventsOf(unrolled.song, ir::EventKind::NoteCut).empty());
}


