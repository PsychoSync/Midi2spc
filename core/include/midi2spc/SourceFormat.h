#pragma once

#include <cstdint>

namespace midi2spc::ir {

// Where a SongIR came from. MIDI songs use the GM and drum sample logic; tracker
// songs carry their own samples (SongIR::embedded_samples).
enum class SourceFormat : std::uint8_t {
    Midi,
    Mod,
    S3m,
    Xm,
    It
};

} // namespace midi2spc::ir
