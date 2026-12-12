#pragma once

#include "midi2spc/Ir.h"
#include "midi2spc/TrackerLoader.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <utility>
#include <vector>

namespace midi2spc::tracker {

struct UnrollOptions {
    // The walk stops after this many ticks. Guards against modules whose flow
    // never repeats a row (for example, endless speed or tempo changes).
    std::int64_t maxTicks = 2'000'000;
    // Pattern channels whose notes are flagged kEventEchoSend (set by the
    // echo detector).
    std::set<int> echoSendChannels;
};

// What the unrolled song plays. Sample conditioning uses it to choose
// downsampling rates and 9xx block aliases.
struct PlayedUsage {
    // Per ir::Song::samples index: the highest key the sample plays at,
    // counting pitch envelopes, arpeggios and vibrato. -1 when unused.
    std::vector<int> maxKey;
    // (sample index, 9xx offset byte) pairs used on note starts.
    std::set<std::pair<int, int>> offsets;
};

struct UnrollStats {
    std::int64_t rowsPlayed = 0;
    std::int64_t noteStarts = 0;
    // NNA Continue handovers: a voice kept sounding on a background channel.
    std::int64_t noteTails = 0;
    // Largest absolute pitch offset from the sounding key, in cents.
    double maxPitchCents = 0.0;
    bool hitTickLimit = false;
    bool loopDetected = false;
    // The order list has no playable pattern, so nothing plays (libxmp agrees).
    bool noPlayableOrder = false;
    // Effects the unroller does not model, with the number of rows that used
    // them. Key: the libxmp effect code, or 0x100 + the extended code (E-effects).
    std::map<int, int> unsupportedEffects;
};

// Tick-accurate playback of a tracker module. Events, tempo and channels are
// filled in: one channel per voice slot (a new slot is taken when a note
// starts while another still sounds), so NNA tails keep their own channel.
struct UnrolledTracker {
    // A copy of module.song with events, tempo, channels, durationTicks and
    // loopStartTick replaced by the unrolled playback.
    ir::Song song;
    PlayedUsage usage;
    UnrollStats stats;
};

// Walks the order list and patterns in playback order. Speed, tempo, flow
// control and the v1 effects are unrolled to ir::Events, one tick per tracker
// tick. Pitch is in cents from the sounding key. Volume and pan are absolute
// (CC7 and CC10 domains).
[[nodiscard]] UnrolledTracker unrollTracker(
    const TrackerModule& module,
    const UnrollOptions& options = {}
);

} // namespace midi2spc::tracker
