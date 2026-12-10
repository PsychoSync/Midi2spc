#pragma once

#include "midi2spc/BrrCodec.h"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>
#include <vector>

namespace midi2spc {

// A single-cycle waveform built from harmonics, then encoded as BRR.
struct ProceduralWave {
    std::string id;
    int cycleLength = 32;
    int octaveOffset = 0;
    double gMax = 2.0;
    // mode_a_f0_reset: block 0 uses filter 0, so the decoder state resets
    // every cycle. Otherwise the encoder uses mode_b_iir.
    bool f0Reset = false;
    // tanh drive applied after unit normalization; 0 leaves the wave linear.
    double softClip = 0.0;
    // Explicit harmonic amplitudes {k, amplitude}. Empty when formula is set.
    std::vector<std::pair<int, double>> harmonics;
    // Named amplitude formula from the spec; empty when harmonics is used.
    std::string formula;
    double duty = 0.5;
};

// A General MIDI program rendered from one procedural wave.
struct ProceduralProgram {
    int gmProgram = 0;
    std::string name;
    std::string wave;
    int adsr1 = 0x8F;
    int adsr2 = 0xE0;
    // GAIN code for the soft release, or -1 to key off normally.
    int releaseGain = -1;
    bool echo = false;
    double vibratoHz = 0.0;
};

[[nodiscard]] const std::vector<ProceduralWave>& proceduralWaves();
[[nodiscard]] const std::vector<ProceduralProgram>& proceduralPrograms();
[[nodiscard]] const ProceduralProgram* findProceduralProgram(int gmProgram);
[[nodiscard]] const ProceduralWave* findProceduralWave(const std::string& id);

// Bandlimited additive synthesis with the S-DSP Gaussian pre-emphasis, DC
// removed, and peak scaled to 13500 (15-bit S-DSP space).
[[nodiscard]] std::vector<double> synthesizeProceduralWave(
    const ProceduralWave& wave
);

// One S-DSP BRR sample step: returns the 15-bit output and whether the
// unclamped value overflowed.
[[nodiscard]] int sDspDecodeNibble(
    int nibble,
    int shift,
    int filter,
    int old,
    int older,
    bool& overflowed
);

// BRR bytes for one looping cycle of the target waveform (length a multiple
// of 16). The encoder keeps the loop stable under the S-DSP decoder.
[[nodiscard]] std::vector<std::uint8_t> encodeProceduralBrr(
    const std::vector<double>& target,
    bool f0Reset
);

// Pitch register value for a MIDI note from the spec, with the octave clamp
// that keeps it inside 14 bits.
[[nodiscard]] int calcVxPitch(
    int midiNote,
    int cycleLength,
    int octaveOffset = 0
);

// The program's BRR sample, with the wave's pitch basis and the envelope
// from the GM table. The BRR bytes are shared by programs that use the same
// wave.
[[nodiscard]] BrrSample proceduralBrrSample(const ProceduralProgram& program);

// Track and drum assignment strings for procedural programs: "procedural:<gm>".
// Vibrato phase step per driver update (every four milliseconds), in 1/65536
// of a cycle: hz * 65536 * 0.004.
[[nodiscard]] int proceduralVibratoStep(double hz);

[[nodiscard]] std::string proceduralSamplePath(int gmProgram);
[[nodiscard]] std::optional<int> proceduralProgramFromPath(
    const std::string& path
);

} // namespace midi2spc
