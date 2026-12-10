#pragma once

#include "midi2spc/SongIR.h"

#include <array>
#include <cstddef>
#include <utility>

namespace midi2spc {

struct HardwareEchoParameters {
    int edl = 0;
    int efb = 0;
    int evolLeft = 0;
    int evolRight = 0;
    std::array<int, 8> fir = {};
};

struct EchoOptimizationResult {
    SongIR song;
    AramBudget aramBudget;
    HardwareEchoParameters parameters;
    std::size_t removedNoteCount = 0;
    std::size_t echoAramBytes = 0;
};

class EchoOptimizer {
public:
    explicit EchoOptimizer(OptimizerConfig config = {});

    [[nodiscard]] EchoOptimizationResult optimize(
        const SongIR& song,
        const AramBudget& aramBudget = {}
    ) const;

private:
    OptimizerConfig config_;
};

} // namespace midi2spc
