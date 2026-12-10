#include "midi2spc/ProceduralSynth.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <limits>
#include <map>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string_view>

namespace midi2spc {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kSynthPeak = 13'500.0;
constexpr double kOverflowPenalty = 1e15;
constexpr double kInfinity = std::numeric_limits<double>::infinity();
constexpr int kMinNibble = -8;
constexpr int kMaxNibble = 7;
constexpr int kMaxShift = 12;
constexpr int kSamplesPerBlock = 16;
constexpr int kStabilityLoops = 4;
// Block 0 seed refinements: each re-seeds with the cycle's end state.
constexpr int kSeedIterations = 4;
constexpr std::string_view kPathPrefix = "procedural:";

double gaussianPreEmphasis(double normalizedFrequency, double gMax) {
    return std::min(
        std::exp(5.65 * normalizedFrequency * normalizedFrequency),
        gMax
    );
}

double harmonicAmplitude(const ProceduralWave& wave, int k) {
    if (wave.formula.empty()) {
        for (const auto& [harmonic, amplitude] : wave.harmonics) {
            if (harmonic == k) {
                return amplitude;
            }
        }
        return 0.0;
    }
    const std::string& formula = wave.formula;
    if (formula == "triangle_odd_alt_inv_k2") {
        if (k % 2 == 0) {
            return 0.0;
        }
        const double sign = ((k - 1) / 2) % 2 == 0 ? 1.0 : -1.0;
        return sign / (static_cast<double>(k) * k);
    }
    if (formula == "saw_inv_k") {
        return 1.0 / k;
    }
    if (formula == "soft_saw_inv_k1p5_max10") {
        return k <= 10 ? 1.0 / std::pow(static_cast<double>(k), 1.5) : 0.0;
    }
    if (formula == "square_odd_inv_k") {
        return k % 2 == 1 ? 1.0 / k : 0.0;
    }
    if (formula == "pulse") {
        return (2.0 / (kPi * k)) * std::sin(kPi * k * wave.duty);
    }
    throw std::logic_error("Unknown procedural wave formula: " + formula);
}

// The S-DSP predictor for filters 0-3, as in the spec's decoder.
int predictFor(int filter, int old, int older) {
    switch (filter) {
        case 1:
            return old + ((-old) >> 4);
        case 2:
            return old * 2 + ((-(old * 3)) >> 5) - older + (older >> 4);
        case 3:
            return old * 2 +
                   ((-(old + old * 4 + old * 8)) >> 6) - older +
                   ((older * 3) >> 4);
        default:
            return 0;
    }
}

int clampState(double value) {
    return std::clamp(
        static_cast<int>(std::lround(value)),
        -16384,
        16383
    );
}

struct EncodedBlock {
    std::array<int, kSamplesPerBlock> nibbles{};
    std::array<int, kSamplesPerBlock> decoded{};
    int shift = 0;
    int filter = 0;
    bool overflow = false;
    double error = 0.0;
};

// Greedy nibble choice for one block with a fixed filter and shift. Each
// sample takes the nibble whose decoded value is closest to the target.
EncodedBlock encodeBlock(
    const double* target,
    int old,
    int older,
    int filter,
    int shift
) {
    EncodedBlock block;
    block.shift = shift;
    block.filter = filter;
    for (int i = 0; i < kSamplesPerBlock; ++i) {
        double bestScore = kInfinity;
        double bestSquared = 0.0;
        int bestNibble = 0;
        int bestOutput = 0;
        bool bestOverflow = false;
        for (int nibble = kMinNibble; nibble <= kMaxNibble; ++nibble) {
            bool overflowed = false;
            const int output = sDspDecodeNibble(
                nibble,
                shift,
                filter,
                old,
                older,
                overflowed
            );
            const double difference = output - target[i];
            const double squared = difference * difference;
            const double score =
                squared + (overflowed ? kOverflowPenalty : 0.0);
            if (score < bestScore) {
                bestScore = score;
                bestSquared = squared;
                bestNibble = nibble;
                bestOutput = output;
                bestOverflow = overflowed;
            }
        }
        block.nibbles[i] = bestNibble;
        block.decoded[i] = bestOutput;
        block.error += bestSquared;
        block.overflow = block.overflow || bestOverflow;
        older = old;
        old = bestOutput;
    }
    return block;
}

// Encodes blocks 1..count-1 after an already encoded first block, each with
// the (filter, shift) that gives the lowest error from the previous state.
std::vector<EncodedBlock> encodeTail(
    const std::vector<double>& target,
    EncodedBlock first,
    std::size_t blockCount
) {
    std::vector<EncodedBlock> blocks{first};
    for (std::size_t index = 1; index < blockCount; ++index) {
        const int old = blocks.back().decoded[kSamplesPerBlock - 1];
        const int older = blocks.back().decoded[kSamplesPerBlock - 2];
        std::optional<EncodedBlock> best;
        double bestScore = kInfinity;
        for (int filter = 0; filter <= 3; ++filter) {
            for (int shift = 0; shift <= kMaxShift; ++shift) {
                EncodedBlock candidate = encodeBlock(
                    &target[index * kSamplesPerBlock],
                    old,
                    older,
                    filter,
                    shift
                );
                const double score =
                    candidate.error +
                    (candidate.overflow ? kOverflowPenalty : 0.0);
                if (score < bestScore) {
                    bestScore = score;
                    best = candidate;
                }
            }
        }
        blocks.push_back(*best);
    }
    return blocks;
}

struct LoopCheck {
    bool overflow = false;
    bool stable = false;
    double meanSquaredError = 0.0;
};

// Decodes the encoded cycle for four loops from a cleared state. The result
// is stable when the decoder state after loop 3 equals the state after loop 4.
LoopCheck checkLoops(
    const std::vector<EncodedBlock>& blocks,
    const std::vector<double>& target
) {
    const std::size_t cycle = target.size();
    std::vector<int> output;
    output.reserve(cycle * kStabilityLoops);
    LoopCheck check;
    int old = 0;
    int older = 0;
    for (int loop = 0; loop < kStabilityLoops; ++loop) {
        for (const EncodedBlock& block : blocks) {
            for (int i = 0; i < kSamplesPerBlock; ++i) {
                bool overflowed = false;
                const int sample = sDspDecodeNibble(
                    block.nibbles[i],
                    block.shift,
                    block.filter,
                    old,
                    older,
                    overflowed
                );
                check.overflow = check.overflow || overflowed;
                output.push_back(sample);
                older = old;
                old = sample;
            }
        }
    }
    const std::size_t loop3End = 3 * cycle;
    const std::size_t loop4End = 4 * cycle;
    check.stable =
        output[loop3End - 1] == output[loop4End - 1] &&
        output[loop3End - 2] == output[loop4End - 2];
    double squared = 0.0;
    for (std::size_t i = 0; i < cycle; ++i) {
        const double difference =
            output[loop3End + i] - target[i];
        squared += difference * difference;
    }
    check.meanSquaredError = squared / static_cast<double>(cycle);
    return check;
}

std::vector<std::uint8_t> toBytes(const std::vector<EncodedBlock>& blocks) {
    std::vector<std::uint8_t> bytes;
    bytes.reserve(blocks.size() * 9);
    for (std::size_t index = 0; index < blocks.size(); ++index) {
        const EncodedBlock& block = blocks[index];
        const bool last = index + 1 == blocks.size();
        bytes.push_back(static_cast<std::uint8_t>(
            (block.shift << 4) | (block.filter << 2) | 0x02 | (last ? 0x01 : 0)
        ));
        for (int i = 0; i < kSamplesPerBlock; i += 2) {
            bytes.push_back(static_cast<std::uint8_t>(
                ((block.nibbles[i] & 0x0F) << 4) |
                (block.nibbles[i + 1] & 0x0F)
            ));
        }
    }
    return bytes;
}

std::vector<std::uint8_t> encodeWaveBytes(const ProceduralWave& wave) {
    return encodeProceduralBrr(synthesizeProceduralWave(wave), wave.f0Reset);
}

// Encoded waves are shared by every program that uses them.
std::vector<std::uint8_t> cachedWaveBytes(const ProceduralWave& wave) {
    static std::mutex mutex;
    static std::map<std::string, std::vector<std::uint8_t>> cache;
    const std::lock_guard<std::mutex> lock(mutex);
    const auto found = cache.find(wave.id);
    if (found != cache.end()) {
        return found->second;
    }
    std::vector<std::uint8_t> bytes = encodeWaveBytes(wave);
    cache.emplace(wave.id, bytes);
    return bytes;
}

ProceduralWave harmonicWave(
    std::string id,
    int cycleLength,
    int octaveOffset,
    double gMax,
    std::vector<std::pair<int, double>> harmonics,
    double softClip = 0.0
) {
    ProceduralWave wave;
    wave.id = std::move(id);
    wave.cycleLength = cycleLength;
    wave.octaveOffset = octaveOffset;
    wave.gMax = gMax;
    wave.softClip = softClip;
    wave.harmonics = std::move(harmonics);
    return wave;
}

ProceduralWave formulaWave(
    std::string id,
    int cycleLength,
    double gMax,
    std::string formula,
    double duty = 0.5
) {
    ProceduralWave wave;
    wave.id = std::move(id);
    wave.cycleLength = cycleLength;
    wave.gMax = gMax;
    wave.formula = std::move(formula);
    wave.duty = duty;
    return wave;
}

std::vector<ProceduralWave> buildWaves() {
    std::vector<ProceduralWave> waves;
    waves.push_back(harmonicWave("W_SINE", 32, 0, 1.4, {{1, 1.0}}));
    waves.push_back(formulaWave("W_TRI", 32, 1.6, "triangle_odd_alt_inv_k2"));
    waves.push_back(formulaWave("W_SAW", 32, 2.5, "saw_inv_k"));
    waves.push_back(formulaWave("W_SSAW", 32, 1.6, "soft_saw_inv_k1p5_max10"));
    {
        ProceduralWave square = formulaWave("W_SQR", 16, 2.2, "square_odd_inv_k");
        square.f0Reset = true;
        waves.push_back(square);
    }
    waves.push_back(formulaWave("W_PLS25", 32, 2.2, "pulse", 0.25));
    waves.push_back(formulaWave("W_PLS12", 32, 2.5, "pulse", 0.125));
    waves.push_back(harmonicWave(
        "W_ORG_DRAW", 32, -1, 2.0, {{1, 1.0}, {2, 1.0}, {3, 1.0}}
    ));
    waves.push_back(harmonicWave(
        "W_ORG_PERC", 32, -1, 2.2, {{1, 0.9}, {2, 1.0}, {3, 0.8}, {6, 0.7}}
    ));
    waves.push_back(harmonicWave(
        "W_ORG_ROCK",
        64,
        -1,
        2.4,
        {{1, 1.0}, {2, 1.0}, {3, 1.0}, {4, 1.0}, {6, 0.75}, {8, 0.75},
         {10, 0.5}, {12, 0.5}, {16, 0.9}},
        1.6
    ));
    waves.push_back(harmonicWave(
        "W_ORG_PIPE",
        64,
        -1,
        2.2,
        {{1, 1.0}, {2, 1.0}, {4, 1.0}, {8, 0.9}, {12, 0.5}, {16, 0.8}}
    ));
    waves.push_back(harmonicWave(
        "W_BELL",
        32,
        0,
        2.4,
        {{1, 1.0}, {3, 0.45}, {6, 0.35}, {11, 0.30}, {14, 0.25}}
    ));
    waves.push_back(harmonicWave(
        "W_HOLLOW",
        32,
        0,
        1.8,
        {{1, 1.0}, {2, 0.25}, {3, 0.60}, {5, 0.35}, {7, 0.15}}
    ));
    waves.push_back(harmonicWave(
        "W_BASS",
        64,
        0,
        2.0,
        {{1, 1.0}, {2, 0.85}, {3, 0.65}, {4, 0.45}, {5, 0.30}, {6, 0.20}}
    ));
    waves.push_back(harmonicWave(
        "W_FIFTHS",
        64,
        -1,
        2.4,
        {{2, 1.0}, {3, 0.85}, {4, 0.50}, {6, 0.42}, {8, 0.25}, {9, 0.28},
         {12, 0.17}}
    ));
    return waves;
}

struct ProgramRow {
    int gm;
    const char* name;
    const char* wave;
    int adsr1;
    int adsr2;
    int releaseGain;
    bool echo;
    double vibratoHz;
};

std::vector<ProceduralProgram> buildPrograms() {
    static constexpr std::array<ProgramRow, 34> rows{{
        {16, "Drawbar Organ", "W_ORG_DRAW", 0xFF, 0xE0, -1, false, 6.0},
        {17, "Percussive Organ", "W_ORG_PERC", 0xEF, 0x80, -1, false, 0.0},
        {18, "Rock Organ", "W_ORG_ROCK", 0xFF, 0xE0, -1, false, 6.5},
        {19, "Church Organ", "W_ORG_PIPE", 0xFC, 0xE0, 0xB0, true, 0.0},
        {20, "Reed Organ", "W_PLS25", 0xFD, 0xE0, -1, false, 0.0},
        {21, "Accordion", "W_PLS12", 0xFD, 0xE0, -1, false, 5.0},
        {22, "Harmonica", "W_PLS25", 0xFC, 0xE0, -1, false, 5.5},
        {23, "Tango Accordion", "W_SAW", 0xFD, 0xE0, -1, false, 0.0},
        {38, "Synth Bass 1", "W_BASS", 0xDF, 0x6E, -1, false, 0.0},
        {39, "Synth Bass 2", "W_PLS25", 0xEF, 0x50, -1, false, 0.0},
        {80, "Lead 1 Square", "W_SQR", 0xFF, 0xE4, -1, false, 5.0},
        {81, "Lead 2 Sawtooth", "W_SAW", 0xFF, 0xE4, -1, false, 5.0},
        {82, "Lead 3 Calliope", "W_HOLLOW", 0xFC, 0xE6, 0xB2, true, 5.5},
        {83, "Lead 4 Chiff", "W_TRI", 0xEF, 0xAE, -1, true, 0.0},
        {84, "Lead 5 Charang", "W_PLS12", 0xDF, 0xAE, -1, false, 0.0},
        {85, "Lead 6 Voice", "W_HOLLOW", 0xFA, 0xE0, 0xAE, true, 5.0},
        {86, "Lead 7 Fifths", "W_FIFTHS", 0xFF, 0xE4, -1, true, 0.0},
        {87, "Lead 8 Bass+Lead", "W_BASS", 0xFF, 0xC6, -1, false, 0.0},
        {88, "Pad 1 New Age", "W_BELL", 0xEA, 0xAC, 0xAC, true, 0.0},
        {89, "Pad 2 Warm", "W_SSAW", 0xF8, 0xE0, 0xAA, true, 0.0},
        {90, "Pad 3 Polysynth", "W_SAW", 0xDB, 0xA6, 0xAE, true, 0.0},
        {91, "Pad 4 Choir", "W_HOLLOW", 0xF9, 0xE0, 0xAC, true, 4.5},
        {92, "Pad 5 Bowed", "W_SSAW", 0xF7, 0xE0, 0xAA, true, 0.0},
        {93, "Pad 6 Metallic", "W_BELL", 0xF9, 0xC8, 0xAC, true, 0.0},
        {94, "Pad 7 Halo", "W_TRI", 0xF8, 0xE0, 0xAA, true, 0.0},
        {95, "Pad 8 Sweep", "W_PLS25", 0xF7, 0xE0, 0xAA, true, 0.0},
        {96, "FX 1 Rain", "W_BELL", 0xDF, 0x72, 0xAE, true, 0.0},
        {97, "FX 2 Soundtrack", "W_FIFTHS", 0xF8, 0xE0, 0xAA, true, 0.0},
        {98, "FX 3 Crystal", "W_BELL", 0xCF, 0x52, 0xAE, true, 0.0},
        {99, "FX 4 Atmosphere", "W_TRI", 0xEA, 0xA8, 0xAC, true, 0.0},
        {100, "FX 5 Brightness", "W_PLS12", 0xEF, 0x8E, 0xAE, true, 0.0},
        {101, "FX 6 Goblins", "W_HOLLOW", 0xF8, 0xE0, 0xAC, true, 4.0},
        {102, "FX 7 Echoes", "W_TRI", 0xF9, 0xCC, 0xAA, true, 0.0},
        {103, "FX 8 Sci-Fi", "W_PLS12", 0xFB, 0xC8, 0xAE, true, 4.5},
    }};
    std::vector<ProceduralProgram> programs;
    programs.reserve(rows.size());
    for (const ProgramRow& row : rows) {
        ProceduralProgram program;
        program.gmProgram = row.gm;
        program.name = row.name;
        program.wave = row.wave;
        program.adsr1 = row.adsr1;
        program.adsr2 = row.adsr2;
        program.releaseGain = row.releaseGain;
        program.echo = row.echo;
        program.vibratoHz = row.vibratoHz;
        programs.push_back(std::move(program));
    }
    return programs;
}

} // namespace

const std::vector<ProceduralWave>& proceduralWaves() {
    static const std::vector<ProceduralWave> waves = buildWaves();
    return waves;
}

const std::vector<ProceduralProgram>& proceduralPrograms() {
    static const std::vector<ProceduralProgram> programs = buildPrograms();
    return programs;
}

const ProceduralProgram* findProceduralProgram(int gmProgram) {
    for (const ProceduralProgram& program : proceduralPrograms()) {
        if (program.gmProgram == gmProgram) {
            return &program;
        }
    }
    return nullptr;
}

const ProceduralWave* findProceduralWave(const std::string& id) {
    for (const ProceduralWave& wave : proceduralWaves()) {
        if (wave.id == id) {
            return &wave;
        }
    }
    return nullptr;
}

std::vector<double> synthesizeProceduralWave(const ProceduralWave& wave) {
    const int n = wave.cycleLength;
    if (n < kSamplesPerBlock || n % kSamplesPerBlock != 0) {
        throw std::invalid_argument(
            "Procedural cycle length must be a multiple of 16: " + wave.id
        );
    }
    std::vector<double> x(static_cast<std::size_t>(n), 0.0);
    const int maxHarmonic = (n - 1) / 2;
    for (int k = 1; k <= maxHarmonic; ++k) {
        const double amplitude = harmonicAmplitude(wave, k);
        if (amplitude == 0.0) {
            continue;
        }
        const double weight =
            amplitude *
            gaussianPreEmphasis(static_cast<double>(k) / n, wave.gMax);
        for (int i = 0; i < n; ++i) {
            x[static_cast<std::size_t>(i)] +=
                weight * std::sin(2.0 * kPi * k * i / n);
        }
    }

    double peak = 0.0;
    for (const double value : x) {
        peak = std::max(peak, std::abs(value));
    }
    if (peak <= 0.0) {
        return x;
    }
    for (double& value : x) {
        value /= peak;
    }
    if (wave.softClip > 0.0) {
        for (double& value : x) {
            value = std::tanh(wave.softClip * value);
        }
    }

    double mean = 0.0;
    for (const double value : x) {
        mean += value;
    }
    mean /= n;
    peak = 0.0;
    for (double& value : x) {
        value -= mean;
        peak = std::max(peak, std::abs(value));
    }
    if (peak > 0.0) {
        for (double& value : x) {
            value *= kSynthPeak / peak;
        }
    }
    return x;
}

int sDspDecodeNibble(
    int nibble,
    int shift,
    int filter,
    int old,
    int older,
    bool& overflowed
) {
    // (nibble << shift) >> 1, written as a multiplication to stay defined.
    int sample = (nibble * (1 << shift)) >> 1;
    sample += predictFor(filter, old, older);
    overflowed = sample < -16384 || sample > 16383;
    sample = std::clamp(sample, -32768, 32767);
    return ((sample + 16384) & 0x7FFF) - 16384;
}

std::vector<std::uint8_t> encodeProceduralBrr(
    const std::vector<double>& target,
    bool f0Reset
) {
    const std::size_t cycle = target.size();
    if (cycle < kSamplesPerBlock || cycle % kSamplesPerBlock != 0) {
        throw std::invalid_argument(
            "Procedural BRR needs a multiple of 16 samples"
        );
    }
    const std::size_t blockCount = cycle / kSamplesPerBlock;

    if (!f0Reset) {
        // mode_b_iir: block 0 is seeded with the state it sees on the loops
        // after the first. The seed is refined to the cycle's own end state,
        // which makes the decoder settle. Filter 0 is also allowed for block
        // 0: it ignores the state, so it is stable by construction, and it
        // often gives the best fit.
        const int seedOld0 = clampState(target[cycle - 1]);
        const int seedOlder0 = clampState(target[cycle - 2]);
        std::optional<std::vector<EncodedBlock>> best;
        double bestMeanSquared = kInfinity;
        for (int filter = 0; filter <= 3; ++filter) {
            for (int shift = 0; shift <= kMaxShift; ++shift) {
                int seedOld = seedOld0;
                int seedOlder = seedOlder0;
                for (int iteration = 0; iteration < kSeedIterations;
                     ++iteration) {
                    const EncodedBlock first = encodeBlock(
                        target.data(),
                        seedOld,
                        seedOlder,
                        filter,
                        shift
                    );
                    std::vector<EncodedBlock> blocks =
                        encodeTail(target, first, blockCount);
                    const LoopCheck check = checkLoops(blocks, target);
                    if (!check.overflow && check.stable &&
                        check.meanSquaredError < bestMeanSquared) {
                        bestMeanSquared = check.meanSquaredError;
                        best = blocks;
                    }
                    const int endOld = blocks.back().decoded[kSamplesPerBlock - 1];
                    const int endOlder = blocks.back().decoded[kSamplesPerBlock - 2];
                    if (filter == 0 ||
                        (endOld == seedOld && endOlder == seedOlder)) {
                        break;
                    }
                    seedOld = endOld;
                    seedOlder = endOlder;
                }
            }
        }
        if (best.has_value()) {
            return toBytes(*best);
        }
    }

    // mode_a_f0_reset: block 0 uses filter 0, which ignores the decoder
    // state, so every cycle starts from the same state.
    std::optional<EncodedBlock> first;
    double bestScore = kInfinity;
    for (int shift = 0; shift <= kMaxShift; ++shift) {
        EncodedBlock candidate =
            encodeBlock(target.data(), 0, 0, 0, shift);
        const double score =
            candidate.error +
            (candidate.overflow ? kOverflowPenalty : 0.0);
        if (score < bestScore) {
            bestScore = score;
            first = candidate;
        }
    }
    return toBytes(encodeTail(target, *first, blockCount));
}

int calcVxPitch(int midiNote, int cycleLength, int octaveOffset) {
    int effectiveNote = midiNote + octaveOffset * 12;
    while (true) {
        const double frequency =
            440.0 * std::pow(2.0, (effectiveNote - 69) / 12.0);
        const long pitch = std::lround(
            frequency * 4096.0 * cycleLength / 32'000.0
        );
        if (pitch <= 0x3FFF) {
            return static_cast<int>(std::max(1L, pitch));
        }
        effectiveNote -= 12;
    }
}

BrrSample proceduralBrrSample(const ProceduralProgram& program) {
    const ProceduralWave* wave = findProceduralWave(program.wave);
    if (wave == nullptr) {
        throw std::invalid_argument(
            "Unknown procedural wave: " + program.wave
        );
    }
    BrrSample brr;
    brr.bytes = cachedWaveBytes(*wave);
    // Playing the cycle at this rate, with this root, gives calcVxPitch.
    brr.sampleRate = wave->cycleLength * 440;
    brr.basePitch = 69 - 12 * wave->octaveOffset;
    brr.adsr1 = program.adsr1;
    brr.adsr2 = program.adsr2;
    brr.loopStartBlock = 0;
    brr.autoOctaveClamp = true;
    return brr;
}

int proceduralVibratoStep(double hz) {
    return static_cast<int>(std::lround(hz * 65'536.0 * 0.004));
}

std::string proceduralSamplePath(int gmProgram) {
    return std::string(kPathPrefix) + std::to_string(gmProgram);
}

std::optional<int> proceduralProgramFromPath(const std::string& path) {
    if (path.rfind(kPathPrefix, 0) != 0) {
        return std::nullopt;
    }
    try {
        const int gmProgram = std::stoi(path.substr(kPathPrefix.size()));
        if (findProceduralProgram(gmProgram) != nullptr) {
            return gmProgram;
        }
    } catch (const std::exception&) {
    }
    return std::nullopt;
}

} // namespace midi2spc
