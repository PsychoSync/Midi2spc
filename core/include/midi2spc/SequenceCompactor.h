#pragma once

#include "midi2spc/SongIR.h"

#include <cstddef>
#include <cstdint>
#include <vector>

namespace midi2spc {

enum class CompactSequenceOp : std::uint8_t {
    NoteOn,
    NoteOff,
    PitchSlide,
    Controller,
    Wait,
    Transpose
};

inline int compactSequencePriority(
    CompactSequenceOp op
) noexcept {
    switch (op) {
        case CompactSequenceOp::NoteOff:
            return 0;
        case CompactSequenceOp::Controller:
            return 1;
        case CompactSequenceOp::PitchSlide:
            return 2;
        case CompactSequenceOp::NoteOn:
            return 3;
        case CompactSequenceOp::Wait:
            return 4;
        case CompactSequenceOp::Transpose:
            return 5;
    }
    return 10;
}

struct CompactSequenceEvent {
    std::int64_t tick = 0;
    int channel = 0;
    CompactSequenceOp op = CompactSequenceOp::Wait;
    int pitch = 0;
    int velocity = 0;
    int durationTicks = 0;
    int controller = 0;
    int value = 0;
    std::size_t sampleIndex = 0;
    int adsr1 = 0;
    int adsr2 = 0;
    int gain = 0;
    int transpose = 0;
    bool isPercussion = false;
    double milliseconds = 0.0;
    // Per-channel volumes (0..127); -1 uses velocity for that channel.
    int velocityLeft = -1;
    int velocityRight = -1;
};

struct SequenceBar {
    std::vector<CompactSequenceEvent> events;
    int transpose = 0;
    std::size_t signature = 0;
    double startMilliseconds = 0.0;
    double endMilliseconds = 0.0;
};

struct SequenceSubroutine {
    std::vector<CompactSequenceEvent> events;
    int occurrenceCount = 0;
    std::size_t compressedBytes = 0;
    double startMilliseconds = 0.0;
    double endMilliseconds = 0.0;
};

struct SequenceCompactionResult {
    std::vector<CompactSequenceEvent> rawEvents;
    std::vector<SequenceBar> mainBars;
    std::vector<SequenceSubroutine> subroutines;
    std::size_t rawBytes = 0;
    std::size_t compressedBytes = 0;
    std::size_t subroutineCount = 0;
    std::size_t loopCount = 0;
    int effectivePpq = 48;
};

class SequenceCompactor {
public:
    explicit SequenceCompactor(OptimizerConfig config = {});

    [[nodiscard]] SequenceCompactionResult compact(
        const SongIR& song,
        const std::vector<CompactSequenceEvent>& events
    ) const;

private:
    OptimizerConfig config_;
};

} // namespace midi2spc
