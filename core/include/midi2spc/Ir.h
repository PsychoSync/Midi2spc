#pragma once

#include "midi2spc/SongIR.h"
#include "midi2spc/SourceFormat.h"

#include <cstdint>
#include <string>
#include <vector>

// Format-neutral song representation. MIDI keeps its own parser and SongIR
// path for now; tracker modules (MOD, S3M, XM, IT) are loaded into ir::Song
// and lowered to SongIR by ir::toSongIR (a later phase).
namespace midi2spc::ir {

// Timing. Trackers use ticksPerQuarter = 24: one IR tick is one tracker tick.
// Speed sets the ticks per row and never changes the tick length. Tempo (BPM)
// sets the tick length: one quarter note lasts 60'000'000 / bpm microseconds,
// so a tracker tick lasts 2'500'000 / bpm microseconds, exact at any Speed.
// The tempo is stored as BPM (SongIR's TempoEvent) so the conversion back to
// SongIR stays exact.
inline constexpr int kTrackerTicksPerQuarter = 24;

[[nodiscard]] inline double microsecondsPerQuarterNote(double bpm) {
    return 60'000'000.0 / bpm;
}

enum class EventKind : std::uint8_t {
    NoteOn,      // key, velocity, instrument (-1 = channel's current instrument)
    NoteOff,     // key: key-off for the channel's note with that key
    NoteFade,    // key: release at the instrument's fadeout rate (NNA Fade)
    NoteCut,     // key: stop now (tracker ^^^, NNA Cut)
    Instrument,  // instrument: sets the channel default, makes no sound
    Volume,      // value: 0..127 (MIDI CC7 domain; trackers scale from 0..64)
    Pan,         // value: 0..127, 64 = centre (MIDI CC10 domain)
    Pitch,       // value: cents relative to the sounding note's key
    Controller   // controller + value: other CCs and unmapped effects
};

// NoteOn flag: the voice was pushed to a background channel by an NNA Continue
// action and keeps sounding after a newer note starts on its pattern channel.
inline constexpr std::uint8_t kEventNnaTail = 1;
// NoteOn flag: the note's pattern channel sends through the S-DSP echo.
inline constexpr std::uint8_t kEventEchoSend = 2;

// Sorted by tick. At equal ticks, NoteOff, NoteFade and NoteCut come before
// Instrument and NoteOn, so a retrigger on the same tick releases first.
struct Event {
    std::int64_t tick = 0;
    std::uint16_t channel = 0;           // index into Song::channels
    EventKind kind = EventKind::NoteOn;
    std::uint8_t key = 0;                // note kinds, 0..127
    std::uint8_t velocity = 0;           // NoteOn, 0..127
    std::uint8_t controller = 0;         // Controller only
    std::int16_t instrument = -1;        // NoteOn, Instrument: index into Song::instruments
    std::int32_t value = 0;              // Volume, Pan, Pitch, Controller
    // Sample offset (effect 9xx), in frames from the sample start. Applies to
    // the NoteOn it is attached to. 0 = play from the start.
    std::uint32_t sampleOffsetFrames = 0;
    // kEvent* bits. Set on NoteOn events only.
    std::uint8_t flags = 0;
    // Tracker NoteOn only: the pattern channel that started the note, which
    // keeps its voice choice stable across repeats. -1 when unknown.
    std::int16_t patternChannel = -1;
};

struct Channel {
    std::string name;
    // MIDI only: source track and channel. Trackers leave these at their
    // defaults and use the pattern channel index.
    std::int32_t sourceTrack = 0;
    std::int16_t midiChannel = -1;
    // Hint for voice allocation (was Track::priority_weight). Decisions stay
    // in OptimizerConfig.
    std::int32_t priority = 0;
    bool percussion = false;
    // Tracker starting state from the module. Pan is 0..255 with 128 centre;
    // volume is 0..64.
    int initialPan = 128;
    int initialVolume = 64;
    // Tracker only: a background channel holding a voice that an NNA
    // Continue left sounding. Set once the channel carries such a voice.
    bool nnaTail = false;
};

// Loop type. PingPong is unrolled into a forward loop before emitting.
enum class LoopMode : std::uint8_t {
    None,
    Forward,
    PingPong
};

struct Sample {
    std::string name;
    // Mono signed 16-bit PCM for the sample's original frames. Tracker 8-bit
    // data is scaled to 16 bits. Bidirectional loop tails added by the loader
    // are excluded. Empty when libxmp did not load the sample data.
    std::vector<std::int16_t> pcm;
    // Playback rate (Hz) at key 60 with the sub-instrument's transpose and
    // finetune applied. Derived as 8363 * 2^((transpose * 128 + finetune) /
    // 1536), which is libxmp's c2spd convention. Taken from the first
    // sub-instrument that uses the sample.
    double c5Speed = 8363.0;
    LoopMode loop = LoopMode::None;
    std::uint32_t loopStart = 0;   // frames
    std::uint32_t loopEnd = 0;     // frames, exclusive
    // Set with loop == LoopMode::None.
    bool isOneShot = false;
};

// Sample tuning and pitch. A sub-instrument's transpose and finetune are
// already inside its sample's c5Speed. A note therefore plays at its key plus
// the keymap transpose only, relative to key 60 at c5Speed.

// Envelope point: tick is the envelope's own x-axis (libxmp frames), value is
// the level in the envelope's native range.
struct EnvelopePoint {
    std::int32_t tick = 0;
    std::int32_t value = 0;
};

// The indices are point indices into points, not ticks.
struct Envelope {
    bool enabled = false;       // on
    bool sustain = false;       // hold at sustainStart..sustainEnd while the key is down
    bool sustainLoop = false;   // loop sustainStart..sustainEnd
    bool loop = false;          // loop loopStart..loopEnd
    bool carry = false;         // don't reset the position on a new note
    int sustainStart = 0;
    int sustainEnd = 0;
    int loopStart = 0;
    int loopEnd = 0;
    std::vector<EnvelopePoint> points;
};

// Behavior when a new note starts on a channel that is already sounding
// (NNA), and when a new note matches a sounding one (DCT/DCA). Values follow
// IT. MIDI sets Continue, since MIDI never cuts a note on retrigger.
enum class NewNoteAction : std::uint8_t {
    Cut,
    Continue,
    Off,
    Fade
};

enum class DuplicateCheck : std::uint8_t {
    Off,
    Note,
    Sample,
    Instrument
};

enum class DuplicateAction : std::uint8_t {
    Cut,
    Off,
    Fade
};

struct VoicePolicy {
    NewNoteAction newNoteAction = NewNoteAction::Cut;
    DuplicateCheck duplicateCheck = DuplicateCheck::Off;
    DuplicateAction duplicateAction = DuplicateAction::Cut;
};

struct AutoVibrato {
    int waveform = 0;
    int depth = 0;
    int rate = 0;
    int sweep = 0;
};

// One sample-level playback setting of an instrument. An instrument has one
// sub-instrument per sample it can use (IT, XM multisample).
struct SubInstrument {
    int sampleIndex = -1;        // into Song::samples; -1 = none
    int defaultVolume = 64;      // 0..64
    int globalVolume = 64;       // 0..64
    int pan = 128;               // 0..255, 128 = centre
    int transpose = 0;           // semitones
    int finetune = 0;            // 1/128 semitone
    int randomVolume = 0;        // IT random volume variation
    int initialCutoff = 0;       // IT filter
    int initialResonance = 0;    // IT filter
    VoicePolicy voice;
    AutoVibrato vibrato;
};

struct KeyMapEntry {
    std::uint8_t subInstrument = 0;  // index into Instrument::subs
    std::int8_t transpose = 0;       // semitones added to the played key
};

struct Instrument {
    std::string name;
    int globalVolume = 128;
    // Fadeout per tick once the key is released, in libxmp's units (libxmp
    // 4.7.4 stores IT fadeout times 64).
    int fadeout = 0;
    Envelope volumeEnvelope;
    Envelope panningEnvelope;
    Envelope pitchEnvelope;
    // One entry per key, 0..120 (libxmp's XMP_MAX_KEYS = 121 entries).
    std::vector<KeyMapEntry> keymap;
    std::vector<SubInstrument> subs;
};

struct Song {
    SourceFormat format = SourceFormat::Midi;
    std::string title;
    std::string sourcePath;
    int ticksPerQuarter = 48;
    std::int64_t durationTicks = 0;
    // Tick where the song's natural loop starts, or -1 when it does not loop
    // (ends on an end marker, or hit the unroller's tick limit).
    std::int64_t loopStartTick = -1;
    // Tracker songs: ticks where a bar may start (pattern starts and every 16
    // rows). Compaction slices bars there. Empty for MIDI.
    std::vector<std::int64_t> barBoundaries;
    std::vector<TempoEvent> tempo;
    std::vector<TimeSignatureEvent> timeSignatures;
    std::vector<Channel> channels;
    std::vector<Instrument> instruments;
    std::vector<Sample> samples;
    std::vector<Event> events;
};

} // namespace midi2spc::ir
