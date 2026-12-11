#pragma once

#include "midi2spc/SongIR.h"
#include "midi2spc/SoundFontBank.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

namespace midi2spc {

struct AllocatedVoice {
    int channel = 0;
    int trackIndex = 0;
    std::size_t originalNoteIndex = 0;
    std::int64_t startTick = 0;
    std::int64_t durationTicks = 0;
    int pitch = 0;
    int velocity = 0;
    int srcn = 0;
    int bakedSampleId = -1;
    int adsr1 = 0x8F;
    int adsr2 = 0xE0;
    int gain = 0;
    double pitchSlideSemitones = 0.0;
    int priorityWeight = 0;
    int gmProgram = -1;
    bool isPercussion = false;
    std::string bundledSamplePath;
    int sourceMidiChannel = -1;
    int gmBank = 0;
    // Which SoundFont layer of the note this voice plays (0 for one layer).
    int layerIndex = 0;
    // Tracker notes: pan at the start (0..127, 64 centred) and the echo send.
    int pan = 64;
    // Tracker notes (0 / false for MIDI): fade rate at key-off, NNA tail
    // status, one-shot sample status and the echo send.
    int releaseGain = 0;
    double releaseTicks = 0.0;
    bool isNnaTail = false;
    bool isOneShot = false;
    bool echoSend = false;
};

struct VoiceStealEvent {
    std::int64_t tick = 0;
    int channel = 0;
    int stolenTrackIndex = 0;
    int stolenPitch = 0;
    int incomingTrackIndex = 0;
    int incomingPitch = 0;
};

struct VoiceAllocationResult {
    SongIR song;
    std::vector<AllocatedVoice> allocations;
    std::vector<VoiceStealEvent> stealEvents;
    int originalPeakPolyphony = 0;
    int compactedPeakPolyphony = 0;
    int totalVoiceSteals = 0;
    std::size_t inputNoteCount = 0;
    std::size_t allocatedNoteCount = 0;
    std::size_t truncatedNoteCount = 0;
    // Steals that cut a note still sounding at its written end, as opposed
    // to a sustain tail that had already released its key.
    std::size_t soundingNoteCutCount = 0;
    std::size_t droppedNoteCount = 0;
    bool preservedAllNoteOns = false;

    int original_peak_polyphony = 0;
    int compacted_peak_polyphony = 0;
    int total_voice_steals = 0;
};

class VoiceAllocator {
public:
    // With a SoundFont, a note takes one voice per layer its zones play, as
    // the SoundFont defines them. Without one, every note takes one voice.
    explicit VoiceAllocator(
        OptimizerConfig config = {},
        std::shared_ptr<const SoundFontBank> soundFont = nullptr
    );

    [[nodiscard]] VoiceAllocationResult allocate(const SongIR& song) const;

private:
    OptimizerConfig config_;
    std::shared_ptr<const SoundFontBank> soundFont_;
};

} // namespace midi2spc
