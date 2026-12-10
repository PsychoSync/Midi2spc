#pragma once

#include "midi2spc/SongIR.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace midi2spc {

enum class DrumCategory {
    Kick,
    Snare,
    HiHat,
    Tom,
    Cymbal,
    AuxPercussion,
    Other
};

struct GmPercussionInfo {
    int noteNumber = 0;
    std::string name = "Unknown Percussion";
    DrumCategory category = DrumCategory::Other;
};

struct DrumKitPieceUsage {
    int noteNumber = 0;
    std::string name;
    DrumCategory category = DrumCategory::Other;
    std::size_t hitCount = 0;
    // BRR bytes the piece takes; analyze() does not know the sample, so the
    // caller fills it in (zero until then).
    std::size_t projectedBrrBytes = 0;
};

class DrumDetector {
public:
    static SongIR detect(
        const SongIR& song,
        const std::vector<std::int8_t>& trackOverrides = {}
    );

    [[nodiscard]] static GmPercussionInfo percussionInfo(
        int noteNumber
    );

    [[nodiscard]] static std::vector<DrumKitPieceUsage>
    analyze(const SongIR& song);

    [[nodiscard]] static bool isStandardKitProgram(int program);
};

} // namespace midi2spc
