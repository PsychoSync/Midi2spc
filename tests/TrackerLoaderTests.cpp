#include "midi2spc/TrackerLoader.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace {

using Bytes = std::vector<std::uint8_t>;
using midi2spc::tracker::Cell;
using midi2spc::tracker::TrackerModule;
namespace ir = midi2spc::ir;

void put8(Bytes& bytes, unsigned value) {
    bytes.push_back(static_cast<std::uint8_t>(value & 0xFF));
}

void put16le(Bytes& bytes, unsigned value) {
    put8(bytes, value);
    put8(bytes, value >> 8);
}

void put16be(Bytes& bytes, unsigned value) {
    put8(bytes, value >> 8);
    put8(bytes, value);
}

void put32le(Bytes& bytes, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        put8(bytes, value >> shift);
    }
}

// Writes text padded with zeros to `size` bytes.
void putText(Bytes& bytes, std::string_view text, std::size_t size) {
    for (std::size_t index = 0; index < size; ++index) {
        put8(bytes, index < text.size() ? static_cast<unsigned char>(text[index]) : 0);
    }
}

void putZeros(Bytes& bytes, std::size_t count) {
    bytes.insert(bytes.end(), count, 0);
}

// Writes bytes to a fresh file in a temporary directory and removes the
// directory when the test ends.
class TempModule {
public:
    TempModule(const std::string& name, const Bytes& bytes)
        : directory_(std::filesystem::temp_directory_path() /
                     "midi2spc-tracker-loader-tests") {
        std::filesystem::create_directories(directory_);
        path_ = directory_ / name;
        std::ofstream out(path_, std::ios::binary);
        out.write(reinterpret_cast<const char*>(bytes.data()),
                  static_cast<std::streamsize>(bytes.size()));
    }
    ~TempModule() { std::filesystem::remove_all(directory_); }
    TempModule(const TempModule&) = delete;
    TempModule& operator=(const TempModule&) = delete;

    [[nodiscard]] std::string path() const { return path_.string(); }

private:
    std::filesystem::path directory_;
    std::filesystem::path path_;
};

// A 4-channel ProTracker module. Sample 1 is one-shot (8 frames), sample 2
// loops (16 frames, loop at frames 4..16). Pattern 0 row 0 channel 0 plays
// period 428 (C-2) with sample 1.
Bytes buildMod() {
    Bytes bytes;
    putText(bytes, "MOD test", 20);
    for (int index = 0; index < 31; ++index) {
        if (index == 0) {
            putText(bytes, "Plain", 22);
            put16be(bytes, 4);       // length in words (8 frames)
            put8(bytes, 0);          // finetune
            put8(bytes, 64);         // volume
            put16be(bytes, 0);       // loop start, words
            put16be(bytes, 1);       // loop length 1 word: no loop
        } else if (index == 1) {
            putText(bytes, "Looped", 22);
            put16be(bytes, 8);       // 16 frames
            put8(bytes, 0);
            put8(bytes, 64);
            put16be(bytes, 2);       // loop starts at frame 4
            put16be(bytes, 6);       // loop length 6 words = 12 frames
        } else {
            putZeros(bytes, 22 + 6);  // name, length, finetune, volume, loop start
            put16be(bytes, 1);       // no loop
        }
    }
    put8(bytes, 1);                  // song length
    put8(bytes, 0x7F);               // restart
    put8(bytes, 0);                  // order 0 is pattern 0
    putZeros(bytes, 127);
    bytes.insert(bytes.end(), {'M', '.', 'K', '.'});

    // Pattern 0: 64 rows x 4 channels x 4 bytes.
    for (int row = 0; row < 64; ++row) {
        for (int channel = 0; channel < 4; ++channel) {
            if (row == 0 && channel == 0) {
                put8(bytes, 0x01);   // sample 1 high nibble 0, period 428 high
                put8(bytes, 0xAC);   // period 428 low byte
                put8(bytes, 0x10);   // sample 1 low nibble, no effect
                put8(bytes, 0x00);
            } else {
                putZeros(bytes, 4);
            }
        }
    }
    // Sample data, signed 8-bit.
    for (const int value : {-128, -64, 0, 63, 127, -1, 1, 2}) {
        put8(bytes, static_cast<unsigned>(value));
    }
    for (int frame = 0; frame < 16; ++frame) {
        put8(bytes, static_cast<unsigned>(frame * 8 - 64));
    }
    return bytes;
}

// A 4-channel FastTracker II module with a 16-bit ping-pong sample and linear
// frequencies. The note is C-4 (XM note 49). The sample is delta-encoded as
// XM requires.
Bytes buildXm() {
    Bytes bytes;
    putText(bytes, "Extended Module: ", 17);
    putText(bytes, "XM test", 20);
    put8(bytes, 0x1A);
    putText(bytes, "Test", 20);
    put16le(bytes, 0x0104);          // version
    put32le(bytes, 276);             // header size, including this field
    put16le(bytes, 1);               // song length
    put16le(bytes, 0);               // restart
    put16le(bytes, 4);               // channels
    put16le(bytes, 1);               // patterns
    put16le(bytes, 1);               // instruments
    put16le(bytes, 0x0001);          // flags: linear periods
    put16le(bytes, 6);               // speed
    put16le(bytes, 125);             // BPM
    putZeros(bytes, 256);            // order table

    // Pattern 0: unpacked cells of note, instrument, volume, effect, param.
    put32le(bytes, 9);
    put8(bytes, 0);
    put16le(bytes, 64);
    put16le(bytes, 64 * 4 * 5);
    for (int row = 0; row < 64; ++row) {
        for (int channel = 0; channel < 4; ++channel) {
            if (row == 0 && channel == 0) {
                bytes.insert(bytes.end(), {49, 1, 0, 0, 0});
            } else {
                putZeros(bytes, 5);
            }
        }
    }

    // Instrument: 263-byte header, one sample.
    put32le(bytes, 263);
    putText(bytes, "XM instrument", 22);
    put8(bytes, 0);
    put16le(bytes, 1);               // samples
    put32le(bytes, 40);              // sample header size
    putZeros(bytes, 208 + 22);       // instrument body, no envelopes

    // Sample header: lengths and loop points are in bytes.
    put32le(bytes, 16);
    put32le(bytes, 4);
    put32le(bytes, 12);
    put8(bytes, 64);                 // volume
    put8(bytes, 0);                  // finetune
    put8(bytes, 16 | 2);             // 16-bit, ping-pong loop
    put8(bytes, 128);                // pan
    put8(bytes, 0);                  // relative note
    put8(bytes, 0);
    putText(bytes, "XM sample", 22);

    int previous = 0;
    for (const int value : {-32768, -1000, 0, 1000, 32767, -5, 5, 42}) {
        put16le(bytes, static_cast<unsigned>(value - previous) & 0xFFFF);
        previous = value;
    }
    return bytes;
}

// An Impulse Tracker module with a linear flag, a fading NNA, a volume
// envelope, a 22050 Hz 8-bit ping-pong sample, and C-5 (IT note 60) on row 0.
Bytes buildIt() {
    constexpr std::uint32_t instrumentOffset = 206;
    constexpr std::uint32_t sampleHeaderOffset = 760;
    constexpr std::uint32_t sampleDataOffset = 840;
    constexpr std::uint32_t patternOffset = 848;

    Bytes bytes;
    bytes.insert(bytes.end(), {'I', 'M', 'P', 'M'});
    putText(bytes, "IT test", 26);
    put8(bytes, 0);
    put8(bytes, 0);
    put16le(bytes, 2);               // order count
    put16le(bytes, 1);               // instruments
    put16le(bytes, 1);               // samples
    put16le(bytes, 1);               // patterns
    put16le(bytes, 0x0214);          // created by IT 2.14
    put16le(bytes, 0x0200);          // compatible with IT 2.00
    put16le(bytes, 0x000C);          // flags: instruments, linear slides
    put16le(bytes, 0);               // special
    put8(bytes, 128);                // global volume
    put8(bytes, 48);                 // mixing volume
    put8(bytes, 6);                  // speed
    put8(bytes, 125);                // tempo
    put8(bytes, 128);                // separation
    put8(bytes, 0);                  // pitch wheel depth
    put16le(bytes, 0);               // message length
    put32le(bytes, 0);               // message offset
    put32le(bytes, 0);
    for (int channel = 0; channel < 64; ++channel) {
        put8(bytes, 32);             // channel pan
    }
    for (int channel = 0; channel < 64; ++channel) {
        put8(bytes, 64);             // channel volume
    }
    put8(bytes, 0);
    put8(bytes, 255);                // end of order list
    put32le(bytes, instrumentOffset);
    put32le(bytes, sampleHeaderOffset);
    put32le(bytes, patternOffset);
    REQUIRE(bytes.size() == instrumentOffset);

    // Instrument (554 bytes).
    bytes.insert(bytes.end(), {'I', 'M', 'P', 'I'});
    putZeros(bytes, 12);             // filename
    put8(bytes, 0);
    put8(bytes, 3);                  // NNA: fade
    put8(bytes, 1);                  // DCT: note
    put8(bytes, 1);                  // DCA: note off (IT: 0 cut, 1 off, 2 fade)
    put16le(bytes, 64);              // fadeout
    put8(bytes, 0);
    put8(bytes, 0);
    put8(bytes, 128);                // global volume
    put8(bytes, 32);                 // default pan
    put8(bytes, 0);
    put8(bytes, 0);
    put16le(bytes, 0);
    put8(bytes, 1);                  // samples in instrument
    put8(bytes, 0);
    putText(bytes, "IT instrument", 26);
    put8(bytes, 0);
    put8(bytes, 0);
    put8(bytes, 0);
    put8(bytes, 0);
    put16le(bytes, 0);
    for (int note = 0; note < 120; ++note) {
        put8(bytes, note);           // note maps to itself
        put8(bytes, 1);              // sample 1
    }
    // Volume envelope: on, two points (64 at tick 0, 0 at tick 20).
    put8(bytes, 0x01);
    put8(bytes, 2);
    putZeros(bytes, 4);
    put8(bytes, 64);
    put16le(bytes, 0);
    put8(bytes, 0);
    put16le(bytes, 20);
    putZeros(bytes, 23 * 3 + 1);
    putZeros(bytes, 82 + 82 + 4);    // panning and pitch envelopes off

    // Sample header (80 bytes).
    bytes.insert(bytes.end(), {'I', 'M', 'P', 'S'});
    putZeros(bytes, 12);
    put8(bytes, 0);
    put8(bytes, 64);                 // global volume
    put8(bytes, 0x10 | 0x40 | 0x01); // exists, loop, ping-pong loop
    put8(bytes, 64);                 // volume
    putText(bytes, "IT sample", 26);
    put8(bytes, 0x01);               // signed samples
    put8(bytes, 0);
    put32le(bytes, 8);               // length in frames
    put32le(bytes, 2);               // loop start
    put32le(bytes, 8);               // loop end
    put32le(bytes, 22050);           // C-5 speed
    put32le(bytes, 0);
    put32le(bytes, 0);
    put32le(bytes, sampleDataOffset);
    putZeros(bytes, 4);

    // Sample data: 8 signed bytes.
    for (const int value : {-128, -64, 0, 63, 127, -1, 1, 2}) {
        put8(bytes, static_cast<unsigned>(value));
    }
    REQUIRE(bytes.size() == patternOffset);

    // Packed pattern: 64 rows. Row 0 has note C-5 with instrument 1 on
    // channel 1. The other rows are empty.
    put16le(bytes, 68);              // packed data length
    put16le(bytes, 64);              // rows
    put16le(bytes, 0);               // reserved, skipped by libxmp
    put16le(bytes, 0);
    bytes.insert(bytes.end(), {0x81, 0x03, 60, 1, 0x00});
    putZeros(bytes, 63);
    return bytes;
}

std::vector<std::int16_t> scaled8(std::initializer_list<int> values) {
    std::vector<std::int16_t> out;
    for (const int value : values) {
        out.push_back(static_cast<std::int16_t>(value * 256));
    }
    return out;
}

} // namespace

TEST_CASE("Tracker loader reads a ProTracker MOD fixture", "[tracker]") {
    TempModule file("test.mod", buildMod());
    const TrackerModule module =
        midi2spc::tracker::loadTrackerModule(file.path());

    CHECK(module.format == ir::SourceFormat::Mod);
    CHECK(module.channelCount == 4);
    CHECK(module.initialSpeed == 6);
    CHECK(module.volumeBase == 64);
    CHECK_FALSE(module.linearFrequencies);
    CHECK(module.song.tempo.front().bpm == 125.0);
    CHECK(module.song.ticksPerQuarter == 24);
    REQUIRE(module.orders.size() == 1);
    CHECK(module.orders.front() == 0);
    REQUIRE(module.patterns.size() == 1);
    CHECK(module.patterns.front().rows == 64);

    // Period 428 is C-2 in ProTracker, which is MIDI key 60 (middle C). The
    // libxmp note code for MIDI key k is k + 1.
    const Cell& first = module.patterns.front().cells.front();
    CHECK(first.note == 61);
    CHECK(first.instrument == 1);

    REQUIRE(module.song.samples.size() == 31);
    const ir::Sample& plain = module.song.samples[0];
    CHECK(plain.name == "Plain");
    CHECK(plain.pcm == scaled8({-128, -64, 0, 63, 127, -1, 1, 2}));
    CHECK(plain.loop == ir::LoopMode::None);
    CHECK(plain.isOneShot);
    // libxmp plays ProTracker modules on the PAL Amiga clock: C-4 is 8287 Hz.
    CHECK(plain.c5Speed == Catch::Approx(8287.0).epsilon(0.001));

    const ir::Sample& looped = module.song.samples[1];
    CHECK(looped.pcm.size() == 16);
    CHECK(looped.loop == ir::LoopMode::Forward);
    CHECK(looped.loopStart == 4);
    CHECK(looped.loopEnd == 16);
    CHECK_FALSE(looped.isOneShot);
}

TEST_CASE("Tracker loader reads an FastTracker II fixture", "[tracker]") {
    TempModule file("test.xm", buildXm());
    const TrackerModule module =
        midi2spc::tracker::loadTrackerModule(file.path());

    CHECK(module.format == ir::SourceFormat::Xm);
    CHECK(module.linearFrequencies);
    CHECK(module.channelCount == 4);
    CHECK(module.initialSpeed == 6);
    CHECK(module.song.tempo.front().bpm == 125.0);

    // XM note 49 is C-4, the middle C of MIDI key 60, so the code is 61.
    const Cell& first = module.patterns.front().cells.front();
    CHECK(first.note == 61);
    CHECK(first.instrument == 1);

    REQUIRE(module.song.instruments.size() == 1);
    const ir::Instrument& instrument = module.song.instruments.front();
    REQUIRE(instrument.subs.size() == 1);
    CHECK(instrument.subs.front().sampleIndex == 0);
    CHECK(instrument.keymap[60].subInstrument == 0);

    REQUIRE(module.song.samples.size() == 1);
    const ir::Sample& sample = module.song.samples.front();
    CHECK(sample.name == "XM sample");
    const std::vector<std::int16_t> expected = {
        -32768, -1000, 0, 1000, 32767, -5, 5, 42
    };
    CHECK(sample.pcm == expected);
    CHECK(sample.loop == ir::LoopMode::PingPong);
    CHECK(sample.loopStart == 2);
    CHECK(sample.loopEnd == 8);
    CHECK(sample.c5Speed == Catch::Approx(8363.0).epsilon(0.001));
}

TEST_CASE("Tracker loader reads an Impulse Tracker fixture", "[tracker]") {
    TempModule file("test.it", buildIt());
    const TrackerModule module =
        midi2spc::tracker::loadTrackerModule(file.path());

    CHECK(module.format == ir::SourceFormat::It);
    CHECK(module.linearFrequencies);
    CHECK(module.initialSpeed == 6);
    CHECK(module.song.tempo.front().bpm == 125.0);
    REQUIRE(module.orders.size() == 2);
    CHECK(module.orders.back() == 0xFF);

    const Cell& first = module.patterns.front().cells.front();
    CHECK(first.note == 61);
    CHECK(first.instrument == 1);

    REQUIRE(module.song.instruments.size() == 1);
    const ir::Instrument& instrument = module.song.instruments.front();
    CHECK(instrument.fadeout == 4096);  // IT fadeout 64, libxmp 4.7.4 scales by 64
    CHECK(instrument.subs.front().voice.newNoteAction ==
          ir::NewNoteAction::Fade);
    CHECK(instrument.subs.front().voice.duplicateCheck ==
          ir::DuplicateCheck::Note);
    CHECK(instrument.subs.front().voice.duplicateAction ==
          ir::DuplicateAction::Off);
    CHECK(instrument.volumeEnvelope.enabled);
    REQUIRE(instrument.volumeEnvelope.points.size() == 2);
    CHECK(instrument.volumeEnvelope.points[1].tick == 20);
    CHECK(instrument.volumeEnvelope.points[1].value == 0);
    CHECK_FALSE(instrument.panningEnvelope.enabled);

    REQUIRE(module.song.samples.size() == 1);
    const ir::Sample& sample = module.song.samples.front();
    CHECK(sample.pcm == scaled8({-128, -64, 0, 63, 127, -1, 1, 2}));
    CHECK(sample.loop == ir::LoopMode::PingPong);
    CHECK(sample.loopStart == 2);
    CHECK(sample.loopEnd == 8);
    // IT stores the C-5 speed as 22050 Hz, and libxmp keeps it to 1/128
    // semitone, so allow a small tolerance.
    CHECK(sample.c5Speed == Catch::Approx(22050.0).epsilon(0.001));
}

TEST_CASE("Tracker loader rejects files that are not tracker modules",
          "[tracker]") {
    TempModule file("notes.txt",
                    Bytes{'h', 'e', 'l', 'l', 'o', ' ', 't', 'e', 'x', 't'});
    CHECK_THROWS_AS(midi2spc::tracker::loadTrackerModule(file.path()),
                    std::runtime_error);
}
