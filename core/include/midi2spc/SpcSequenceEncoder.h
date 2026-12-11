#pragma once

#include "midi2spc/BrrCodec.h"
#include "midi2spc/EchoOptimizer.h"
#include "midi2spc/SequenceCompactor.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

namespace midi2spc {

// Sequence opcodes read by the SPC700 interpreter. Operands follow each
// opcode in the order listed.
//
// Opcodes 0-12 are single operations. Opcodes 0x40-0x7F are channel families:
// 0x40 | kind << 3 | channel, so the channel costs no operand byte. Opcodes
// 0x80-0xFF are short waits of 1..127 milliseconds: 0x80 | ms.
namespace SpcOp {
constexpr std::uint8_t End = 0;       // (no operands) stop the sequence
constexpr std::uint8_t Wait = 1;      // ms: wait 128..255 milliseconds
constexpr std::uint8_t Call = 5;      // lo, hi: call a subroutine
constexpr std::uint8_t Return = 6;    // (no operands) return from a subroutine
constexpr std::uint8_t Patch = 7;     // lo, hi, value: write one ARAM byte
// base, srcn, adsr1, adsr2, gain, clearMask, setMask: setMask is the voice bit
// when the sample is hardware noise, and both masks update the S-DSP NON register.
constexpr std::uint8_t SetVoice = 8;
// lo, hi: continue the sequence at an ARAM address. Used to loop a song back
// to its loop start.
constexpr std::uint8_t Jump = 12;

constexpr std::uint8_t Family = 0x40;     // 0x40 | kind << 3 | channel
constexpr std::uint8_t ShortWait = 0x80;  // 0x80 | ms, for 1..127 milliseconds

// Family kinds. Operands follow the family opcode.
namespace Kind {
constexpr std::uint8_t NoteOff = 0;        // (no operands) key off the channel
constexpr std::uint8_t NoteOn = 1;         // pitchLo, pitchHi, volumeLeft, volumeRight
// Same as NoteOn with one volume byte for both channels; used when they match.
constexpr std::uint8_t NoteOnMono = 2;     // pitchLo, pitchHi, volume
// Plays with the channel's current volume, which the encoder knows is unchanged.
constexpr std::uint8_t NoteOnSameVol = 3;  // pitchLo, pitchHi
constexpr std::uint8_t PitchSet = 4;       // pitchLo, pitchHi: write the pitch only
constexpr std::uint8_t VolumeSet = 5;      // volumeLeft, volumeRight
// index: loads the sample's SRCN, ADSR and GAIN from the driver's table, sets
// the channel's echo send and vibrato, and clears the channel's noise bit.
constexpr std::uint8_t SetSample = 6;
// gain: exponential GAIN decay instead of key-off. The voice's ADSR must be
// restored by its next SetSample.
constexpr std::uint8_t Release = 7;
}

constexpr std::uint8_t family(std::uint8_t kind, int channel) {
    return static_cast<std::uint8_t>(
        Family | (kind << 3) | (channel & 7)
    );
}
}

// Per-sample data the encoder needs to set up a voice and compute pitch.
struct EncoderSample {
    int srcn = 0;
    int adsr1 = 0x8F;
    int adsr2 = 0xE0;
    int gain = 0;
    // The voice is sent to the echo buffer.
    bool echo = false;
    // Vibrato phase step per driver update (16-bit); 0 means no vibrato.
    int vibratoStep = 0;
    BrrSample pitchSource;
    bool fixedPercussionPitch = false;
    // The voice plays the S-DSP noise generator instead of its BRR data.
    bool hardwareNoise = false;
};

struct SpcDriverParameters {
    std::uint16_t driverAddress = 0x0600;
    std::uint16_t directoryAddress = 0x0200;
    HardwareEchoParameters echo;
    // S-DSP noise clock (FLG bits 0-4), used by voices with hardwareNoise.
    std::uint8_t noiseClock = 0;
    // EON value at start: voices that do not set their echo flag through
    // SetSample keep it (0xFF when the song has its own echo, else 0).
    std::uint8_t echoDefault = 0;
    // Set when some sample needs the extended table (flags and vibrato step)
    // and the driver code that uses it. Songs without procedural echo or
    // vibrato keep the original driver and its 4-byte table.
    bool extendedSamples = false;
    bool perVoiceEcho = false;
    bool vibrato = false;
    // Tracker songs: encode one stream per S-DSP voice, shared subroutines
    // included, when that is smaller than the single-stream sequence.
    bool perVoice = false;
    // A song that repeats: after durationMilliseconds the sequence jumps back
    // to the first event at or after startMilliseconds, so the window from
    // there repeats in step.
    struct SequenceLoop {
        bool enabled = false;
        double startMilliseconds = 0.0;
        double durationMilliseconds = 0.0;
    };
    SequenceLoop loop;
};

struct SpcDriverImage {
    // Interpreter, DSP setup, subroutines, and main sequence, placed at
    // driverAddress in ARAM.
    std::vector<std::uint8_t> bytes;
    std::size_t codeBytes = 0;
    std::size_t sequenceBytes = 0;
    std::size_t emittedNoteOnCount = 0;
    std::map<int, std::size_t> emittedPitchCounts;
    // Subroutines in the sequence, and whether it is the per-voice layout.
    std::size_t subroutineCount = 0;
    bool perVoice = false;
};

[[nodiscard]] SpcDriverImage encodeSpcDriver(
    const SequenceCompactionResult& compaction,
    const std::vector<EncoderSample>& samples,
    const SpcDriverParameters& parameters
);

// Encoded size of one block of events, used by the compactor to decide
// whether a subroutine saves space. It matches the real encoder exactly
// because it runs the same encoder without sample data.
[[nodiscard]] std::size_t estimateSequenceBlockBytes(
    const std::vector<CompactSequenceEvent>& events,
    double originMilliseconds,
    double endMilliseconds
);

} // namespace midi2spc
