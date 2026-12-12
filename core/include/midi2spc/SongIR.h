#pragma once

#include "midi2spc/EmbeddedSample.h"
#include "midi2spc/SmartTrimLevel.h"
#include "midi2spc/SourceFormat.h"
#include "midi2spc/TrackerSampleDownsampling.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

namespace midi2spc {

struct PcmSample;

struct TempoEvent {
    std::int64_t tick = 0;
    double bpm = 0.0;
};

struct TimeSignatureEvent {
    std::int64_t tick = 0;
    int numerator = 4;
    int denominator = 4;
    int clocks_per_click = 24;
    int thirty_seconds_per_quarter = 8;
};

struct Note {
    std::int64_t start_tick = 0;
    std::int64_t duration_ticks = 0;
    int pitch = 0;
    int velocity = 0;
    int channel = 0;
    int srcn = 0;
    int gm_program = -1;
    bool is_percussion = false;
    int baked_sample_id = -1;
    int adsr1 = 0x8F;
    int adsr2 = 0xE0;
    int gain = 0;
    double pitch_slide_semitones = 0.0;
    std::string bundled_sample_path;
    int source_midi_channel = -1;
    int gm_bank = 0;
    // Tracker notes only; MIDI leaves these at their defaults.
    // NNA fade or fading key-off decrement per tick in 1/256 of full volume
    // (IT fadeout / 4). 0 = ordinary key-off.
    std::uint8_t release_gain = 0;
    // Tracker notes whose volume envelope keeps decaying after key-off: the
    // ticks for the release to fall from full to 1/256, fitted to that decay.
    // 0 = use release_gain.
    double release_ticks = 0.0;
    bool is_nna_tail = false;
    bool is_one_shot = false;
    // Tracker only: the note's pattern channel sends its sample to the S-DSP
    // echo (see TrackerEchoDetector).
    bool echo_send = false;
    // Tracker only: the pattern channel that started the note (-1 for MIDI
    // and unknown). Voice choice uses it to keep a channel on the same voice.
    int pattern_channel = -1;
    // Tracker notes: pan at the note's start, 0..127 with 64 centred. It sets
    // the note's start levels. Later changes arrive as stereo-level controllers.
    int pan = 64;
};

struct SustainSpan {
    int track = 0;
    int channel = 0;
    std::int64_t start_tick = 0;
    std::int64_t end_tick = 0;
};

// Tracker songs: one controller that sets both S-DSP volume registers from a
// note's volume and pan. value = volume * 256 + pan (each 0..127). Volume and
// pan changes both use it, so neither overwrites the other.
inline constexpr int kTrackerStereoController = 100;

struct ControllerEvent {
    int track = 0;
    int channel = 0;
    std::int64_t tick = 0;
    int controller = 0;
    int value = 0;
    bool pitchBend = false;
    // Pitch-bend sensitivity in semitones for the bend that produced
    // `value`, which is stored as semitones * 256.
    double pitchBendRange = 2.0;
};

struct MidiChannelMetadata {
    int channel = 0;
    int bankSelectMsb = -1;
    int bankSelectLsb = -1;
    std::vector<int> programs;
    bool hasPitchBend = false;
    bool hasSustain = false;
    bool isDrum = false;
    std::string drumDetectionReason;
};

struct TrackEffect {
    int effectId = 0;
    int controller = -1;
    bool pitchBend = false;
    bool sustain = false;
    std::string name;
    int eventCount = 0;
};

struct Track {
    int index = 0;
    std::string name;
    std::vector<Note> notes;
    int priority_weight = 0;
    std::vector<int> channels;
    std::vector<int> programs;
    std::string gm_instrument_name = "Unknown Instrument";
    bool isDrumTrack = false;
    std::string drumDetectionReason;
    std::vector<MidiChannelMetadata> channelMetadata;
    bool hasPitchBend = false;
    bool hasSustain = false;
    std::size_t controllerEventCount = 0;
    std::vector<TrackEffect> effects;
};

// One voice that a tracker echo channel was folded into: its source channel
// plays the echo through the S-DSP echo unit, and the copy is removed.
struct EchoLinkHint {
    int sourceChannel = 0;
    int echoChannel = 0;
    int lagRows = 0;
    double delayMilliseconds = 0.0;
    double levelRatio = 0.0;
    std::size_t matchedNotes = 0;
    double matchFraction = 0.0;
};

// Tracker echo detection result carried on the SongIR. edl/efb/evol program
// the S-DSP echo when active.
struct TrackerEchoHint {
    bool active = false;
    int edl = 0;
    int efb = 0;
    int evol = 0;
    std::vector<EchoLinkHint> links;
};

struct SongIR {
    std::string source_path;
    int ticks_per_quarter_note = 0;
    std::int64_t duration_ticks = 0;
    std::vector<TempoEvent> tempo_events;
    std::vector<TimeSignatureEvent> time_signatures;
    std::vector<Track> tracks;
    std::vector<SustainSpan> sustain_spans;
    std::vector<ControllerEvent> controller_events;
    // Tracker songs only: their samples are referenced as embedded:<index>
    // paths and bypass the GM, drum and SoundFont sample logic.
    ir::SourceFormat source_format = ir::SourceFormat::Midi;
    std::vector<EmbeddedSample> embedded_samples;
    // Tracker songs only: the tick the song's detected loop starts at, or -1
    // when the song does not loop. The song repeats from here to duration_ticks.
    std::int64_t loop_start_tick = -1;
    // Tracker songs: where compaction may start a bar (pattern starts and
    // 16-row points, in ticks). Empty for MIDI, which keeps fixed bars.
    std::vector<std::int64_t> bar_boundaries;
    TrackerEchoHint echo_hint;
};

enum class VoicePriorityMode {
    MelodyHighest,
    BassLowest,
    PerTrackWeight
};

enum class SplitMode {
    AutoCapacity,
    EqualParts,
    TimeSeconds,
    Bars
};

// One row of the SoundFont sample table: a MIDI track (its melodic notes) or
// a drum piece (one MIDI note). sampleGroups indexes the native samples the
// row plays; a sample shared by several rows appears in each of them.
struct SoundFontRowPlan {
    bool drum = false;
    int trackIndex = -1;
    int midiNote = -1;
    std::vector<std::size_t> sampleGroups;
};

// Progress and cancellation for a SoundFont conversion compile. Callbacks may
// run on worker threads.
struct SoundFontConversionHooks {
    // Called once before any sample is encoded, with every row's samples.
    std::function<void(const std::vector<SoundFontRowPlan>& rows)> planned;
    // Called when a native sample's BRR is ready: from the cache (fromCache),
    // or from an encode that was stored, with the bytes stored (0 when none).
    // Hardware noise needs no encode, so it is reported as from the cache.
    std::function<void(
        std::size_t sampleGroup,
        bool fromCache,
        std::size_t bytesStored
    )> sampleReady;
    // Set to abandon the compile. Samples not yet encoded are skipped.
    const std::atomic<bool>* cancel = nullptr;
};

struct OptimizerConfig {
    bool removeEmptyTracks = true;
    bool enableSampleMerging = true;
    int chordTickTolerance = 10;
    int minChordOccurrences = 3;
    bool allowPitchShiftedChordReuse = true;
    std::uint32_t defaultMergedSampleBytes = 2048;
    VoicePriorityMode voicePriorityMode = VoicePriorityMode::MelodyHighest;
    bool enableSmartVoiceStealing = true;
    bool dropInnerChordTonesFirst = true;
    bool useAllAvailableVoices = false;
    bool enableDynamicVoiceAllocation = true;
    int sustainTailTruncationThreshold = 6;
    bool extractHardwareEcho = true;
    int maxEchoDelay = 15;
    bool enableHocketChannelPacking = true;
    int minHocketGapMs = 15;
    // Removes leading silence and cuts the decaying tail of one-shot samples
    // (SoundFont natives and bundled non-looping samples). Loops are kept.
    bool smartSampleTrim = false;
    SmartTrimLevel smartSampleTrimLevel = SmartTrimLevel::Safe;
    // Use the S-DSP noise generator for noise-like SoundFont samples.
    bool useHardwareNoise = true;
    // Scale every note so the simulated mix peaks at mixPeakTarget (full scale
    // = 1.0) instead of dividing by the simultaneous voice count.
    bool normalizeMixPeak = true;
    double mixPeakTarget = 0.92;
    bool useUniversalPlaceholderBrr = false;
    bool enableSampleCountReduction = false;
    int maxAllowedSamples = 64;
    bool shareSamplesAcrossSimilarGmPrograms = true;
    bool disableChordBakingWhenSampleLimited = true;
    std::vector<bool> enabledTracks;
    bool enableParallelConversion = true;
    int maxWorkerThreads = 0;
    std::set<std::uint8_t> mutedDrumNotes;
    bool disableMelodicNotes = false;
    bool disablePercussionNotes = false;
    std::vector<std::int8_t> drumTrackOverrides;
    std::map<int, std::string> trackSampleAssignments;
    bool enableSequenceCompression = true;
    // Experimental: tracker songs may use one sequence stream per S-DSP voice
    // (shared subroutines across voices). Off by default; see the per-voice
    // encoder for the timing it still has to settle.
    bool perVoiceSequences = false;
    int targetPpq = 48;
    bool extractSubroutines = true;
    bool enableTransposedSubroutines = true;
    bool thinContinuousControllers = true;
    // Set by the SPC compiler when a lossless sequence does not fit ARAM.
    // Enables quantization and controller thinning even in dynamic mode.
    bool forceLossySequenceCompression = false;
    // Tracker songs: multiplies the controller deadbands when the sequence is
    // thinned. The SPC compiler raises it in retry passes while the image
    // still overflows.
    int trackerThinningScale = 1;
    bool autoAssignBundledSamples = false;
    // Procedural synth fallback: when the BRR pool does not fit ARAM, the
    // whole conversion runs again with SoundFont melodic notes of the GM
    // programs in the procedural table replaced by their procedural sample.
    bool proceduralFallback = false;
    // Set for that second run. Melodic notes with no explicit sample use
    // their procedural sample when the GM program has one.
    bool proceduralSubstitution = false;
    bool enableDynamicSampleOctaves = false;
    std::map<int, int> trackOctaveOffsets;
    std::map<int, int> drumOctaveOffsets;
    // Highest stored rate (Hz) for a track's melodic samples, keyed by track
    // index, and for a drum note's sample, keyed by MIDI note. Absent means
    // native. A cap at or above the native rate changes nothing.
    std::map<int, int> trackSampleRateCaps;
    std::map<int, int> drumSampleRateCaps;
    std::string soundFontPath;
    bool useSoundFontForSpc = false;
    // Converted SoundFont samples (see SoundFontCache). Empty directory or
    // useSoundFontCache false encodes every sample from the font.
    std::string soundFontCacheDirectory;
    bool useSoundFontCache = true;
    // Analysis: size every sample from its frame count without BRR-encoding
    // it or running mix normalization. Byte counts are exact; the SPC image
    // is not built, and the normalization gain stays at 1.
    bool deferSampleEncoding = false;
    // Conversion: store each native sample that the cache misses.
    bool soundFontCacheWriteOnMiss = false;
    // Conversion progress and cancellation. Not owned.
    const SoundFontConversionHooks* soundFontConversionHooks = nullptr;
    // Play every SoundFont layer of a note as its own voice. Off plays only
    // the first matching zone, which uses fewer voices.
    bool playAllSoundFontLayers = true;
    // Upper bounds for the stored rate of SoundFont samples. The rate actually
    // used is the lowest one that keeps the note range audible.
    int soundFontMelodicSampleRate = 32'000;
    int soundFontPercussionSampleRate = 32'000;
    bool splitIntoParts = false;
    int splitPartCount = 2;
    SplitMode splitMode = SplitMode::AutoCapacity;
    std::vector<double> splitPartLengthsSeconds;
    std::vector<int> splitPartLengthsBars;
    std::map<int, int> mergedTrackTargets;
    std::map<int, std::string> drumSampleAssignments;
    // Replaces drum hits that recur as the same simultaneous combination with
    // one trigger playing a baked mix of the bundled drum samples.
    bool enableDrumBaking = false;
    std::uint32_t drumBakeBudgetBytes = 16'384;
    int drumBakeMinHits = 5;
    int drumBakeWindowTicks = 15;
    double drumBakeDbStep = 2.5;
    int drumBakeSampleRate = 16'000;
    std::map<int, std::set<int>> disabledTrackEffects;
    // Tracker songs: fold a delayed, quieter copy of one channel into the
    // channel it copies, and send that channel through the S-DSP echo.
    bool detectEchoChannels = false;
    // Tracker songs: the lowest rate a sample may be downsampled to. Balanced
    // (8 kHz) is the default; Maximum (4 kHz) only when chosen.
    TrackerSampleDownsampling trackerSampleDownsampling =
        TrackerSampleDownsampling::Balanced;
    std::int64_t isolatedPartStartTick = -1;
    std::int64_t isolatedPartEndTick = -1;
};

// Turns off every optimization that changes note content or sample data, so
// the conversion is as close to the source as the S-DSP allows. Voice
// stealing, track selection and the sample source are kept, because the
// song cannot play without them.
inline void disableOptionalOptimizations(OptimizerConfig& config) {
    config.enableSampleMerging = false;
    config.allowPitchShiftedChordReuse = false;
    config.useAllAvailableVoices = false;
    config.extractHardwareEcho = false;
    config.enableHocketChannelPacking = false;
    config.smartSampleTrim = false;
    config.trackSampleRateCaps.clear();
    config.drumSampleRateCaps.clear();
    config.useUniversalPlaceholderBrr = false;
    config.enableSampleCountReduction = false;
    config.shareSamplesAcrossSimilarGmPrograms = false;
    config.disableChordBakingWhenSampleLimited = false;
    config.enableSequenceCompression = false;
    config.extractSubroutines = false;
    config.enableTransposedSubroutines = false;
    config.thinContinuousControllers = false;
    config.enableDynamicSampleOctaves = false;
}

struct MergedSampleRecipe {
    int rootPitch = 0;
    std::vector<int> intervalSemitones;
    std::uint32_t sampleBytes = 0;
    int occurrenceCount = 0;
    int sourceProgram = -1;
    int sourceBank = 0;
    bool sourcePercussion = false;
    // Pre-rendered PCM for a baked drum combo (DrumBaker). Null for chords,
    // which are rendered from the source bank when the SPC is compiled.
    std::shared_ptr<const PcmSample> bakedPcm;
};

struct AramBudget {
    static constexpr std::size_t capacity = 65'536;
    static constexpr std::size_t maxSampleCount = 256;

    std::size_t driver_code = 0;
    std::size_t echo_buffer = 0;
    std::size_t sample_directory = 0;
    std::size_t sequence_bytecode = 0;
    std::size_t brr_sample_pool = 0;
    std::size_t sample_count = 0;

    [[nodiscard]] std::size_t used() const noexcept {
        return driver_code + echo_buffer + sample_directory +
               sequence_bytecode + brr_sample_pool;
    }

    [[nodiscard]] std::size_t remaining() const noexcept {
        const std::size_t total = used();
        return total <= capacity ? capacity - total : 0;
    }

    [[nodiscard]] bool within_limit() const noexcept {
        return used() <= capacity &&
               sample_count <= maxSampleCount;
    }

    [[nodiscard]] bool exceeds_aram_limit() const noexcept {
        return used() > capacity;
    }

    [[nodiscard]] bool exceeds_sample_limit() const noexcept {
        return sample_count > maxSampleCount;
    }

    [[nodiscard]] std::size_t overflow() const noexcept {
        const std::size_t total = used();
        return total > capacity ? total - capacity : 0;
    }
};

SongIR parseMidiFile(const std::string& path);

struct PolyphonyStats {
    int max_simultaneous_notes = 0;
    double average_voice_density = 0.0;
};

PolyphonyStats calculatePolyphony(const SongIR& song);

} // namespace midi2spc
