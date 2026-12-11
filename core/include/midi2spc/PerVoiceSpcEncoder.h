#pragma once

#include "midi2spc/SpcSequenceEncoder.h"

#include <cstdint>
#include <vector>

namespace midi2spc {

// Opcodes of one voice's stream. The voice is the stream's own, so no opcode
// carries a voice index. Operands follow each opcode in the order listed.
namespace PerVoiceOp {
constexpr std::uint8_t End = 0;             // (none) stop this voice
constexpr std::uint8_t Wait8 = 1;           // ms: 128..255 milliseconds
constexpr std::uint8_t Wait16 = 2;          // lo, hi: 256..65535 milliseconds
constexpr std::uint8_t NoteOn = 3;          // pitchLo, pitchHi, volumeLeft, volumeRight
constexpr std::uint8_t NoteOnMono = 4;      // pitchLo, pitchHi, volume
constexpr std::uint8_t NoteOnSameVol = 5;   // pitchLo, pitchHi: volume unchanged
constexpr std::uint8_t NoteOff = 6;         // (none) key off
constexpr std::uint8_t Release = 7;         // gain: exponential GAIN decay
constexpr std::uint8_t SetSample = 8;       // index into the sample table
constexpr std::uint8_t SetPitch = 9;        // pitchLo, pitchHi
constexpr std::uint8_t SetStereoVol = 10;   // volumeLeft, volumeRight
constexpr std::uint8_t SetMonoVol = 11;     // volume (both channels)
constexpr std::uint8_t Call = 12;           // lo, hi: call a shared routine
constexpr std::uint8_t Return = 13;         // (none) return from a routine
constexpr std::uint8_t Jump = 14;           // lo, hi: continue at the loop start
constexpr std::uint8_t ShortWait = 0x80;    // 0x80 | ms: 1..127 milliseconds
}

// True when the per-voice driver can play the song: it has no vibrato, no
// per-voice echo, no extended sample table and no hardware noise.
[[nodiscard]] bool perVoiceSupports(
    const std::vector<EncoderSample>& samples,
    const SpcDriverParameters& parameters
);

// Encodes one stream per S-DSP voice. Bars that repeat exactly, on any voice,
// become one routine that every voice that plays them calls. Each stream is
// timed from cumulative rounded milliseconds, so all voices stay in step, and
// every voice wraps at the loop end to its own loop start.
[[nodiscard]] SpcDriverImage encodePerVoiceDriver(
    const SequenceCompactionResult& compaction,
    const std::vector<EncoderSample>& samples,
    const SpcDriverParameters& parameters
);

} // namespace midi2spc
