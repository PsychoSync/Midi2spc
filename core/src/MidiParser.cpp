#include "midi2spc/SongIR.h"

#include "MidiFile.h"
#include "midi2spc/GmInstruments.h"
#include "midi2spc/DrumDetector.h"

#include <algorithm>
#include <map>
#include <cmath>
#include <set>
#include <stdexcept>
#include <unordered_map>
#include <utility>

namespace midi2spc {
namespace {

// MIDI pitch-bend sensitivity is set per channel with RPN 0 (CC101=0,
// CC100=0, then CC6 semitones and CC38 cents). It defaults to +/-2 semitones
// until a song changes it.
struct PitchBendRange {
    int rpnMsb = 127;
    int rpnLsb = 127;
    int coarseSemitones = 2;
    int fineCents = 0;

    [[nodiscard]] double semitones() const {
        return coarseSemitones + fineCents / 100.0;
    }
};

struct SustainKey {
    int track;
    int channel;

    bool operator==(const SustainKey& other) const noexcept {
        return track == other.track && channel == other.channel;
    }
};

struct SustainKeyHash {
    std::size_t operator()(const SustainKey& key) const noexcept {
        return (static_cast<std::size_t>(key.track) << 32U) ^
               static_cast<std::size_t>(key.channel);
    }
};

std::string channelTrackName(
    const std::string& source,
    int channel
) {
    return source + " - MIDI Ch " +
           std::to_string(channel + 1);
}

void rebuildTrackEffects(
    Track& track,
    const std::vector<ControllerEvent>& events
) {
    track.effects.clear();
    track.controllerEventCount = 0;
    track.hasPitchBend = false;
    std::map<int, std::size_t> effectIndices;
    for (const ControllerEvent& event : events) {
        if (event.track != track.index) {
            continue;
        }
        const int effectId =
            event.pitchBend
                ? 128
                : event.controller;
        auto [entry, inserted] =
            effectIndices.emplace(
                effectId,
                track.effects.size()
            );
        if (inserted) {
            std::string name;
            if (event.pitchBend) {
                name = "Pitch Bend";
            } else {
                switch (effectId) {
                    case 0: name = "Bank Select"; break;
                    case 1: name = "Modulation"; break;
                    case 7: name = "Volume"; break;
                    case 10: name = "Pan"; break;
                    case 11: name = "Expression"; break;
                    case 64: name = "Sustain Pedal"; break;
                    case 65: name = "Portamento"; break;
                    case 71: name = "Filter Resonance"; break;
                    case 74: name = "Brightness"; break;
                    case 84: name = "Portamento Control"; break;
                    default:
                        name = "CC " +
                               std::to_string(effectId);
                        break;
                }
            }
            track.effects.push_back({
                effectId,
                event.pitchBend
                    ? -1
                    : effectId,
                event.pitchBend,
                !event.pitchBend &&
                    effectId == 64,
                name,
                0
            });
        }
        ++track.effects[entry->second].eventCount;
        ++track.controllerEventCount;
        track.hasPitchBend |= event.pitchBend;
    }
}

void splitMultichannelTracks(SongIR& song) {
    std::vector<Track> logicalTracks;
    std::map<std::pair<int, int>, int> logicalIndex;

    for (const Track& source : song.tracks) {
        if (source.channels.size() <= 1) {
            Track logical = source;
            logical.index =
                static_cast<int>(
                    logicalTracks.size()
                );
            if (!logical.channels.empty()) {
                logicalIndex[{
                    source.index,
                    logical.channels.front()
                }] = logical.index;
            }
            logicalTracks.push_back(
                std::move(logical)
            );
            continue;
        }

        for (const int channel :
             source.channels) {
            Track logical = source;
            logical.index =
                static_cast<int>(
                    logicalTracks.size()
                );
            logical.name = channelTrackName(
                source.name,
                channel
            );
            logical.channels = {channel};
            logical.notes.erase(
                std::remove_if(
                    logical.notes.begin(),
                    logical.notes.end(),
                    [channel](const Note& note) {
                        return note
                                   .source_midi_channel !=
                               channel;
                    }
                ),
                logical.notes.end()
            );
            logical.channelMetadata.erase(
                std::remove_if(
                    logical.channelMetadata.begin(),
                    logical.channelMetadata.end(),
                    [channel](
                        const MidiChannelMetadata&
                            metadata
                    ) {
                        return metadata.channel !=
                               channel;
                    }
                ),
                logical.channelMetadata.end()
            );
            logical.programs.clear();
            if (!logical.channelMetadata.empty()) {
                logical.programs =
                    logical.channelMetadata.front()
                        .programs;
            }
            logical.gm_instrument_name =
                channel == 9
                    ? "GM Percussion Kit"
                    : (logical.programs.empty()
                           ? "Unknown Instrument"
                           : gmInstrumentName(
                                 logical.programs.front()
                             ));
            logicalIndex[{
                source.index,
                channel
            }] = logical.index;
            logicalTracks.push_back(
                std::move(logical)
            );
        }
    }

    for (ControllerEvent& event :
         song.controller_events) {
        const auto found =
            logicalIndex.find({
                event.track,
                event.channel
            });
        if (found != logicalIndex.end()) {
            event.track = found->second;
        }
    }
    for (SustainSpan& span :
         song.sustain_spans) {
        const auto found =
            logicalIndex.find({
                span.track,
                span.channel
            });
        if (found != logicalIndex.end()) {
            span.track = found->second;
        }
    }
    song.tracks = std::move(logicalTracks);
    for (Track& track : song.tracks) {
        rebuildTrackEffects(
            track,
            song.controller_events
        );
        track.hasSustain = std::any_of(
            song.sustain_spans.begin(),
            song.sustain_spans.end(),
            [&](const SustainSpan& span) {
                return span.track == track.index;
            }
        );
    }
}

} // namespace

SongIR parseMidiFile(const std::string& path) {
    smf::MidiFile midi;
    if (!midi.read(path) || !midi.status()) {
        throw std::runtime_error("Unable to read Standard MIDI file: " + path);
    }

    midi.makeAbsoluteTicks();
    midi.sortTracks();
    midi.linkNotePairs();

    SongIR song;
    song.source_path = path;
    song.ticks_per_quarter_note = midi.getTicksPerQuarterNote();

    const int track_count = midi.getTrackCount();
    song.tracks.reserve(static_cast<std::size_t>(track_count));

    for (int track_index = 0; track_index < track_count; ++track_index) {
        Track track;
        track.index = track_index;
        track.name = "Track " + std::to_string(track_index + 1);
        std::map<int, std::size_t> channelIndices;
        std::map<int, std::size_t> effectIndices;

        for (int event_index = 0;
             event_index < midi[track_index].getEventCount();
             ++event_index) {
            const smf::MidiEvent& event = midi[track_index][event_index];
            const std::int64_t tick = event.tick;

            if (event.isTrackName()) {
                track.name = event.getMetaContent();
            }

            if (event.isPatchChange()) {
                track.channels.push_back(
                    event.getChannelNibble()
                );
                track.programs.push_back(event[1]);
            }

            if (event.isPatchChange() ||
                event.isController() ||
                event.isPitchbend() ||
                event.isSustain()) {
                const int channel = event.getChannelNibble();
                auto [entry, inserted] =
                    channelIndices.emplace(
                        channel,
                        track.channelMetadata.size()
                    );
                if (inserted) {
                    MidiChannelMetadata metadata;
                    metadata.channel = channel;
                    track.channelMetadata.push_back(metadata);
                }
                MidiChannelMetadata& metadata =
                    track.channelMetadata[entry->second];
                if (event.isPatchChange()) {
                    metadata.programs.push_back(event[1]);
                }
                if (event.isController() &&
                    event.getControllerNumber() == 0) {
                    metadata.bankSelectMsb =
                        event.getControllerValue();
                } else if (event.isController() &&
                           event.getControllerNumber() == 32) {
                    metadata.bankSelectLsb =
                        event.getControllerValue();
                }
                if (event.isSustain()) {
                    metadata.hasSustain = true;
                    track.hasSustain = true;
                }
                if (event.isPitchbend()) {
                    metadata.hasPitchBend = true;
                    track.hasPitchBend = true;
                }
            }

            if (event.isController() ||
                event.isPitchbend()) {
                ++track.controllerEventCount;
                const bool pitchBend =
                    event.isPitchbend();
                const int effectId =
                    pitchBend
                        ? 128
                        : event.getControllerNumber();
                auto [effectEntry, insertedEffect] =
                    effectIndices.emplace(
                        effectId,
                        track.effects.size()
                    );
                if (insertedEffect) {
                    std::string effectName =
                        pitchBend
                            ? "Pitch Bend"
                            : "CC " +
                                std::to_string(
                                    effectId
                                );
                    if (!pitchBend) {
                        switch (effectId) {
                            case 0:
                                effectName =
                                    "Bank Select";
                                break;
                            case 1:
                                effectName =
                                    "Modulation";
                                break;
                            case 7:
                                effectName =
                                    "Volume";
                                break;
                            case 10:
                                effectName =
                                    "Pan";
                                break;
                            case 11:
                                effectName =
                                    "Expression";
                                break;
                            case 64:
                                effectName =
                                    "Sustain Pedal";
                                break;
                            case 65:
                                effectName =
                                    "Portamento";
                                break;
                            case 71:
                                effectName =
                                    "Filter Resonance";
                                break;
                            case 74:
                                effectName =
                                    "Brightness";
                                break;
                            case 84:
                                effectName =
                                    "Portamento Control";
                                break;
                            default:
                                break;
                        }
                    }
                    track.effects.push_back({
                        effectId,
                        pitchBend
                            ? -1
                            : effectId,
                        pitchBend,
                        !pitchBend &&
                            effectId == 64,
                        effectName,
                        0
                    });
                }
                ++track.effects[
                    effectEntry->second
                ].eventCount;
            }

            if (event.isTempo()) {
                song.tempo_events.push_back({
                    tick,
                    event.getTempoBPM()
                });
            }

            if (event.isTimeSignature()) {
                const int numerator = event[3];
                const int denominator_exponent = event[4];
                const int denominator =
                    denominator_exponent >= 0
                        ? (1 << denominator_exponent)
                        : 4;

                song.time_signatures.push_back({
                    tick,
                    numerator,
                    denominator,
                    event[5],
                    event[6]
                });
            }
        }

        std::sort(
            track.channels.begin(),
            track.channels.end()
        );
        track.channels.erase(
            std::unique(
                track.channels.begin(),
                track.channels.end()
            ),
            track.channels.end()
        );
        std::sort(track.programs.begin(), track.programs.end());
        track.programs.erase(
            std::unique(
                track.programs.begin(),
                track.programs.end()
            ),
            track.programs.end()
        );
        if (std::find(
                track.channels.begin(),
                track.channels.end(),
                9
            ) != track.channels.end()) {
            track.gm_instrument_name = "GM Percussion Kit";
        } else if (!track.programs.empty()) {
            track.gm_instrument_name =
                gmInstrumentName(track.programs.front());
        }
        song.tracks.push_back(std::move(track));
    }

    std::unordered_map<SustainKey, std::int64_t, SustainKeyHash> sustain_starts;

    for (int track_index = 0; track_index < track_count; ++track_index) {
        std::vector<std::pair<std::int64_t, std::pair<int, int>>>
            programEvents;
        for (int event_index = 0;
             event_index < midi[track_index].getEventCount();
             ++event_index) {
            const smf::MidiEvent& event = midi[track_index][event_index];
            if (event.isPatchChange()) {
                programEvents.push_back({
                    event.tick,
                    {event.getChannelNibble(), event[1]}
                });
            }
        }

        std::map<int, std::pair<int, int>>
            activeBanks;
        std::map<int, PitchBendRange> pitchBendRanges;
        for (int event_index = 0;
             event_index < midi[track_index].getEventCount();
             ++event_index) {
            const smf::MidiEvent& event = midi[track_index][event_index];
            const std::int64_t tick = event.tick;
            song.duration_ticks = std::max(song.duration_ticks, tick);
            if (event.isController()) {
                PitchBendRange& range =
                    pitchBendRanges[event.getChannelNibble()];
                const int number = event.getControllerNumber();
                const int value = event.getControllerValue();
                if (number == 101) {
                    range.rpnMsb = value;
                } else if (number == 100) {
                    range.rpnLsb = value;
                } else if (range.rpnMsb == 0 &&
                           range.rpnLsb == 0 &&
                           number == 6) {
                    range.coarseSemitones = value;
                } else if (range.rpnMsb == 0 &&
                           range.rpnLsb == 0 &&
                           number == 38) {
                    range.fineCents = value;
                }
            }
            if (event.isController() &&
                event.getControllerNumber() == 0) {
                activeBanks[
                    event.getChannelNibble()
                ].first =
                    event.getControllerValue();
                activeBanks[
                    event.getChannelNibble()
                ].second = 0;
            } else if (
                event.isController() &&
                event.getControllerNumber() == 32
            ) {
                activeBanks[
                    event.getChannelNibble()
                ].second =
                    event.getControllerValue();
            }

            if (event.isNoteOn() && event.getVelocity() > 0) {
                const smf::MidiEvent* linked = event.getLinkedEvent();
                // A note without a note-off sounds until the end of its
                // track. Every note keeps at least one tick so the allocator
                // never silently drops it.
                const std::int64_t trackEnd =
                    midi[track_index].getEventCount() > 0
                        ? midi[track_index].back().tick
                        : tick;
                std::int64_t end_tick =
                    linked != nullptr ? linked->tick : trackEnd;
                if (end_tick <= tick) {
                    end_tick = tick + 1;
                }

                int program = -1;
                for (auto iterator = programEvents.rbegin();
                     iterator != programEvents.rend();
                     ++iterator) {
                    if (iterator->first <= tick &&
                        iterator->second.first ==
                            event.getChannelNibble()) {
                        program = iterator->second.second;
                        break;
                    }
                }
                song.tracks[track_index].notes.push_back({
                    tick,
                    end_tick - tick,
                    event.getKeyNumber(),
                    event.getVelocity(),
                    event.getChannelNibble(),
                    0,
                    program,
                    event.getChannelNibble() == 9,
                    -1,
                    0x8F,
                    0xE0,
                    0,
                    0.0
                });
                song.tracks[track_index]
                    .notes.back()
                    .source_midi_channel =
                    event.getChannelNibble();
                const auto activeBank =
                    activeBanks.find(
                        event.getChannelNibble()
                    );
                if (activeBank !=
                    activeBanks.end()) {
                    song.tracks[track_index]
                        .notes.back()
                        .gm_bank =
                        activeBank->second
                            .second > 0
                            ? activeBank
                                  ->second.first *
                                      128 +
                                  activeBank
                                      ->second.second
                            : activeBank
                                  ->second.first;
                }
                song.tracks[track_index].channels.push_back(
                    event.getChannelNibble()
                );
                song.duration_ticks =
                    std::max(song.duration_ticks, end_tick);
            }

            if (event.isSustain()) {
                const SustainKey key{track_index, event.getChannelNibble()};
                if (event.getControllerValue() >= 64) {
                    if (!sustain_starts.contains(key)) {
                        sustain_starts.emplace(key, tick);
                    }
                } else if (sustain_starts.contains(key)) {
                    const std::int64_t start_tick =
                        sustain_starts.at(key);
                    song.sustain_spans.push_back({
                        track_index,
                        event.getChannelNibble(),
                        start_tick,
                        tick
                    });
                    sustain_starts.erase(key);
                }
            }

            if (event.isController() &&
                (event.getControllerNumber() == 1 ||
                 event.getControllerNumber() == 7 ||
                 event.getControllerNumber() == 10 ||
                 event.getControllerNumber() == 11)) {
                song.controller_events.push_back({
                    track_index,
                    event.getChannelNibble(),
                    tick,
                    event.getControllerNumber(),
                    event.getControllerValue(),
                    false
                });
            }
            if (event.isPitchbend()) {
                const int bend14 =
                    event[1] |
                    (event[2] << 7);
                const PitchBendRange range =
                    pitchBendRanges[event.getChannelNibble()];
                song.controller_events.push_back({
                    track_index,
                    event.getChannelNibble(),
                    tick,
                    128,
                    static_cast<int>(
                        std::lround(
                            ((bend14 - 8192) /
                             8192.0) *
                            range.semitones() *
                            256.0
                        )
                    ),
                    true,
                    range.semitones()
                });
            }
        }
    }

    for (const auto& [key, start_tick] : sustain_starts) {
        song.sustain_spans.push_back({
            key.track,
            key.channel,
            start_tick,
            song.duration_ticks
        });
    }

    for (Track& track : song.tracks) {
        std::sort(
            track.effects.begin(),
            track.effects.end(),
            [](const TrackEffect& left,
               const TrackEffect& right) {
                return left.effectId <
                       right.effectId;
            }
        );
        std::sort(track.channels.begin(), track.channels.end());
        track.channels.erase(
            std::unique(
                track.channels.begin(),
                track.channels.end()
            ),
            track.channels.end()
        );
        if (std::find(
                track.channels.begin(),
                track.channels.end(),
                9
            ) != track.channels.end()) {
            track.gm_instrument_name = "GM Percussion Kit";
        } else if (!track.programs.empty()) {
            track.gm_instrument_name =
                gmInstrumentName(track.programs.front());
        }
    }

    splitMultichannelTracks(song);
    return DrumDetector::detect(song);
}

} // namespace midi2spc
