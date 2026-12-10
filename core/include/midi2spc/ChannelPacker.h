#pragma once

#include "midi2spc/SongIR.h"

#include <cstddef>
#include <utility>

namespace midi2spc {

struct ChannelPackingResult {
    SongIR song;
    std::size_t originalChannelCount = 0;
    std::size_t packedChannelCount = 0;
    int channelsFreed = 0;
};

class ChannelPacker {
public:
    explicit ChannelPacker(OptimizerConfig config = {});

    [[nodiscard]] ChannelPackingResult pack(const SongIR& song) const;

private:
    OptimizerConfig config_;
};

} // namespace midi2spc
