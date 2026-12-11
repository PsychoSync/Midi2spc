#pragma once

#include "midi2spc/Ir.h"
#include "midi2spc/SongIR.h"
#include "midi2spc/TrackerSamplePipeline.h"

namespace midi2spc::ir {

// Lowers an unrolled tracker song (see tracker::unrollTracker) to SongIR. The
// result has source_format set to the module's format and embedded_samples
// from the plan, so notes play through the embedded: path. Notes without a
// sample in the plan are dropped. Pitch bends keep their absolute semitone
// offsets, so wide slides are not clamped.
[[nodiscard]] SongIR toSongIR(
    const Song& song,
    const tracker::TrackerSamplePlan& plan
);

} // namespace midi2spc::ir
