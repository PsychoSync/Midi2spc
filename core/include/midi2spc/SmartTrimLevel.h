#pragma once

namespace midi2spc {

// How far smart trimming cuts a one-shot's tail, from the least to the most.
enum class SmartTrimLevel {
    Safe,
    Balanced,
    Aggressive,
};

} // namespace midi2spc
