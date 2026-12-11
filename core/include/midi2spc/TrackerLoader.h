#pragma once

#include "midi2spc/Ir.h"

#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace midi2spc::tracker {

// One pattern cell as libxmp decodes it. Codes are libxmp's, not the file's:
//   note: 0 = none, 1..120 = libxmp note (MIDI key + 1), 0x81 key-off,
//         0x82 cut, 0x83 fade.
//   instrument: 0 = none, otherwise 1-based.
//   volume: 0 = none, otherwise 1..TrackerModule::volumeBase.
//   effect / effectParam: libxmp's FX_* and EX_* codes (src/effects.h at the
//     pinned libxmp tag); the volume column's effect is in volumeEffect.
struct Cell {
    std::uint8_t note = 0;
    std::uint8_t instrument = 0;
    std::uint8_t volume = 0;
    std::uint8_t effect = 0;
    std::uint8_t effectParam = 0;
    std::uint8_t volumeEffect = 0;
    std::uint8_t volumeEffectParam = 0;
};

struct Pattern {
    int rows = 0;
    // rows * channelCount cells, row-major: cells[row * channelCount + channel].
    std::vector<Cell> cells;
};

struct Sequence {
    int entryPoint = 0;
    int duration = 0;
};

// Everything the loader takes from a module file. `song` is complete for the
// header, tempo, channels, instruments and samples; it has no events yet.
// Those come from unrolling the patterns.
struct TrackerModule {
    ir::SourceFormat format = ir::SourceFormat::Mod;
    std::string formatName;          // libxmp's module type string
    std::string sourcePath;
    int channelCount = 0;
    int initialSpeed = 6;            // ticks per row
    int volumeBase = 64;             // the top of the Cell::volume range
    // Linear periods (XM, IT with the linear flag) or Amiga periods (MOD, S3M,
    // XM and IT with the flag clear).
    bool linearFrequencies = false;
    // S3M header flag 0x40 (ST3 volumes): volume slides also run on the row's
    // first frame.
    bool volumeSlidesEveryFrame = false;
    int restartPosition = 0;
    // Raw order list. Values at or above patterns.size() are libxmp markers:
    // 0xFE skip, 0xFF end.
    std::vector<int> orders;
    std::vector<Sequence> sequences;
    std::vector<Pattern> patterns;
    ir::Song song;
};

// Loads a .mod, .s3m, .xm or .it file with libxmp's loader. Playback is never
// used. Throws std::runtime_error for unreadable files, unknown formats, and
// formats outside the four supported here.
[[nodiscard]] TrackerModule loadTrackerModule(const std::string& path);

// Sustain loop points of an IT sample, in frames. libxmp keeps them in its
// internal state only, so they are read from the IT sample headers.
struct SustainLoopPoints {
    std::uint32_t start = 0;
    std::uint32_t end = 0;
};

// One entry per IT sample slot (index 0 is sample 1): the sustain loop when
// the header has a valid one. Takes the whole file's bytes. Returns an empty
// list for a file that is not an IT module.
[[nodiscard]] std::vector<std::optional<SustainLoopPoints>> parseItSustainLoops(
    const std::vector<std::uint8_t>& file
);

} // namespace midi2spc::tracker
