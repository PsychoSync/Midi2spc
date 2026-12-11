#include "midi2spc/IrLowering.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

namespace midi2spc::ir {
namespace {

// CC numbers the SPC encoder reads for volume and pan.
// The controller number MidiParser uses for pitch-bend records.
constexpr int kPitchBendController = 128;
// Tracker bends are absolute semitone offsets, so the sensitivity field has
// no meaning for them. It keeps the MIDI default.
constexpr double kTrackerBendRange = 2.0;
constexpr double kCentsPerSemitone = 100.0;
constexpr double kBendUnitsPerSemitone = 256.0;

// Pairs a NoteOn with the event that ends it, on one channel.
struct OpenNote {
    bool open = false;
    std::int64_t start = 0;
    int pitch = 0;
    int velocity = 0;
    // Volume and pan now in force (0..127), for the stereo-level controller.
    int volume = 0;
    int pan = 64;
    int fadeout = 0;          // libxmp units, for the fade rate
    bool fadesOnRelease = false;
    bool tail = false;
    bool oneShot = false;
    bool echoSend = false;
    int patternChannel = -1;
    std::string path;
};

// NNA fade decrement per tick, in 1/256 of full volume. libxmp stores the
// fadeout in units of 1/65536 per tick, so this is fadeout / 256. A zero
// fadeout gives an ordinary key-off.
std::uint8_t releaseGainFor(int fadeout) {
    if (fadeout <= 0) {
        return 0;
    }
    return static_cast<std::uint8_t>(std::clamp((fadeout + 128) / 256, 1, 255));
}

// Whether a key-off fades the note out (and so has a release rate). Without a
// volume envelope the note fades; a looping envelope keeps fading. XM with no
// envelope silences the note at once instead, so it has no release rate.
bool releasesWithFade(const Instrument& inst, SourceFormat format) {
    if (inst.volumeEnvelope.enabled) {
        return inst.volumeEnvelope.loop;
    }
    return format != SourceFormat::Xm;
}

// A tracker envelope keeps running after key-off, and its volume falls
// roughly exponentially until the unroller ends the voice at zero. This fits
// the e-folding time of the Volume events that follow the key-off on the same
// channel, and returns the ticks for the S-DSP release to fall from full to
// 1/256 (ln 256 e-folds). Returns 0 when the trail is too short to fit.
double envelopeReleaseTicks(const Song& song, std::size_t noteOff, int volume) {
    if (volume < 2) {
        return 0.0;
    }
    const std::uint16_t channel = song.events[noteOff].channel;
    const std::int64_t start = song.events[noteOff].tick;
    // Least squares of ln(level) against ticks since the key-off. The level
    // at key-off is the first point.
    double count = 0.0;
    double sumT = 0.0;
    double sumY = 0.0;
    double sumTT = 0.0;
    double sumTY = 0.0;
    const auto addPoint = [&](double ticks, int level) {
        if (level < 2) {
            return;
        }
        const double y = std::log(static_cast<double>(level));
        count += 1.0;
        sumT += ticks;
        sumY += y;
        sumTT += ticks * ticks;
        sumTY += ticks * y;
    };
    addPoint(0.0, volume);
    for (std::size_t index = noteOff + 1; index < song.events.size(); ++index) {
        const Event& event = song.events[index];
        if (event.channel != channel) {
            continue;
        }
        if (event.kind == EventKind::NoteOn || event.kind == EventKind::NoteOff ||
            event.kind == EventKind::NoteFade || event.kind == EventKind::NoteCut) {
            break;
        }
        if (event.kind == EventKind::Volume) {
            addPoint(static_cast<double>(event.tick - start), event.value);
        }
    }
    const double denominator = count * sumTT - sumT * sumT;
    if (count < 3.0 || denominator <= 0.0) {
        return 0.0;
    }
    const double slope = (count * sumTY - sumT * sumY) / denominator;
    if (!(slope < 0.0)) {
        return 0.0;
    }
    return (-1.0 / slope) * std::log(256.0);
}

} // namespace


SongIR toSongIR(const Song& song, const tracker::TrackerSamplePlan& plan) {
    SongIR out;
    out.source_path = song.sourcePath;
    out.ticks_per_quarter_note = song.ticksPerQuarter;
    out.duration_ticks = song.durationTicks;
    out.source_format = song.format;
    out.embedded_samples = plan.entries;
    out.loop_start_tick = song.loopStartTick;
    out.bar_boundaries = song.barBoundaries;
    out.tempo_events.assign(song.tempo.begin(), song.tempo.end());
    out.time_signatures = song.timeSignatures;

    out.tracks.resize(song.channels.size());
    for (std::size_t channel = 0; channel < song.channels.size(); ++channel) {
        Track& track = out.tracks[channel];
        track.index = static_cast<int>(channel);
        track.name = song.channels[channel].name;
        track.gm_instrument_name = "Tracker";
    }

    std::vector<OpenNote> open(song.channels.size());
    // One stereo-level controller for the note's current volume and pan.
    const auto pushStereoLevel = [&](std::size_t channel, std::int64_t tick, const OpenNote& note) {
        ControllerEvent controller;
        controller.track = static_cast<int>(channel);
        controller.channel = 0;
        controller.tick = tick;
        controller.controller = kTrackerStereoController;
        controller.value = std::clamp(note.volume, 0, 127) * 256 + note.pan;
        out.controller_events.push_back(controller);
    };
    const auto close = [&](std::size_t channel, std::int64_t tick, std::uint8_t release) {
        OpenNote& note = open[channel];
        if (!note.open) {
            return;
        }
        note.open = false;
        Note lowered;
        lowered.start_tick = note.start;
        lowered.duration_ticks = std::max<std::int64_t>(tick - note.start, 0);
        lowered.pitch = note.pitch;
        lowered.velocity = note.velocity;
        lowered.channel = 0;
        lowered.bundled_sample_path = note.path;
        lowered.release_gain = release;
        lowered.is_nna_tail = note.tail;
        lowered.is_one_shot = note.oneShot;
        lowered.echo_send = note.echoSend;
        lowered.pattern_channel = note.patternChannel;
        lowered.pan = note.pan;
        out.tracks[channel].notes.push_back(std::move(lowered));
    };

    for (std::size_t index = 0; index < song.events.size(); ++index) {
        const Event& event = song.events[index];
        if (event.channel >= song.channels.size()) {
            continue;
        }
        const std::size_t channel = event.channel;
        switch (event.kind) {
            case EventKind::NoteOn: {
                close(channel, event.tick, 0);
                const int key = event.key;
                if (event.instrument < 0 ||
                    event.instrument >= static_cast<int>(song.instruments.size())) {
                    break;
                }
                const Instrument& inst = song.instruments[static_cast<std::size_t>(event.instrument)];
                if (key >= static_cast<int>(inst.keymap.size())) {
                    break;
                }
                const KeyMapEntry& entry = inst.keymap[static_cast<std::size_t>(key)];
                if (entry.subInstrument >= inst.subs.size()) {
                    break;
                }
                const int sampleIndex = inst.subs[entry.subInstrument].sampleIndex;
                if (sampleIndex < 0 || sampleIndex >= static_cast<int>(song.samples.size())) {
                    break;
                }
                const Sample& sample = song.samples[static_cast<std::size_t>(sampleIndex)];
                const std::optional<std::string> path = event.sampleOffsetFrames > 0
                    ? plan.offsetPath(sampleIndex, static_cast<int>(event.sampleOffsetFrames >> 8))
                    : plan.samplePath(sampleIndex);
                if (!path.has_value()) {
                    break;
                }
                OpenNote& note = open[channel];
                note.open = true;
                note.start = event.tick;
                note.pitch = key + entry.transpose;
                note.velocity = event.velocity;
                note.volume = event.velocity;
                note.pan = std::clamp(static_cast<int>(event.value), 0, 127);
                note.fadeout = inst.fadeout;
                note.fadesOnRelease = releasesWithFade(inst, song.format);
                note.tail = (event.flags & kEventNnaTail) != 0;
                note.echoSend = (event.flags & kEventEchoSend) != 0;
                note.patternChannel = event.patternChannel;
                note.oneShot = sample.isOneShot;
                note.path = *path;
                break;
            }
            case EventKind::NoteOff: {
                // A key-off on a fading instrument carries the fade rate, so
                // the release can follow the fadeout. Otherwise a tracker
                // envelope that keeps running after key-off sets the release
                // from its own decay. Without one, the note is a plain key-off.
                const OpenNote& note = open[channel];
                if (note.fadesOnRelease) {
                    close(channel, event.tick, releaseGainFor(note.fadeout));
                    break;
                }
                const double releaseTicks = song.format != SourceFormat::Midi && note.open
                    ? envelopeReleaseTicks(song, index, note.volume)
                    : 0.0;
                close(channel, event.tick, 0);
                if (releaseTicks > 0.0 && !out.tracks[channel].notes.empty()) {
                    out.tracks[channel].notes.back().release_ticks = releaseTicks;
                }
                break;
            }
            case EventKind::NoteCut:
                close(channel, event.tick, 0);
                break;
            case EventKind::NoteFade:
                close(channel, event.tick, releaseGainFor(open[channel].fadeout));
                break;
            case EventKind::Volume: {
                // Only while the note sounds: after its key-off the S-DSP
                // release owns the level, and the voice may be reused.
                if (!open[channel].open) {
                    break;
                }
                open[channel].volume = event.value;
                pushStereoLevel(channel, event.tick, open[channel]);
                break;
            }
            case EventKind::Pan: {
                if (!open[channel].open) {
                    break;
                }
                open[channel].pan = std::clamp(event.value, 0, 127);
                pushStereoLevel(channel, event.tick, open[channel]);
                break;
            }
            case EventKind::Pitch: {
                if (!open[channel].open) {
                    break;
                }
                ControllerEvent controller;
                controller.track = static_cast<int>(channel);
                controller.channel = 0;
                controller.tick = event.tick;
                controller.controller = kPitchBendController;
                controller.pitchBend = true;
                controller.pitchBendRange = kTrackerBendRange;
                controller.value = static_cast<int>(std::lround(
                    event.value * kBendUnitsPerSemitone / kCentsPerSemitone
                ));
                out.controller_events.push_back(controller);
                break;
            }
            case EventKind::Controller: {
                ControllerEvent controller;
                controller.track = static_cast<int>(channel);
                controller.channel = 0;
                controller.tick = event.tick;
                controller.controller = event.controller;
                controller.value = event.value;
                out.controller_events.push_back(controller);
                break;
            }
            case EventKind::Instrument:
                break;
        }
    }
    for (std::size_t channel = 0; channel < open.size(); ++channel) {
        close(channel, song.durationTicks, 0);
    }

    for (Track& track : out.tracks) {
        std::stable_sort(
            track.notes.begin(),
            track.notes.end(),
            [](const Note& left, const Note& right) {
                return left.start_tick < right.start_tick;
            }
        );
    }
    return out;
}

} // namespace midi2spc::ir
