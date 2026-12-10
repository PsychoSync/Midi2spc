#include "midi2spc/DrumDetector.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <map>
#include <string>
#include <string_view>

namespace midi2spc {
namespace {

const std::map<int, std::string_view> percussionNames = {
    {27, "High Q"}, {28, "Slap"},
    {29, "Scratch Push"}, {30, "Scratch Pull"},
    {31, "Sticks"}, {32, "Square Click"},
    {33, "Metronome Click"}, {34, "Metronome Bell"},
    {35, "Acoustic Bass Drum"}, {36, "Bass Drum 1"},
    {37, "Side Stick"}, {38, "Acoustic Snare"},
    {39, "Hand Clap"}, {40, "Electric Snare"},
    {41, "Low Floor Tom"}, {42, "Closed Hi-Hat"},
    {43, "High Floor Tom"}, {44, "Pedal Hi-Hat"},
    {45, "Low Tom"}, {46, "Open Hi-Hat"},
    {47, "Low-Mid Tom"}, {48, "Hi-Mid Tom"},
    {49, "Crash Cymbal 1"}, {50, "High Tom"},
    {51, "Ride Cymbal 1"}, {52, "Chinese Cymbal"},
    {53, "Ride Bell"}, {54, "Tambourine"},
    {55, "Splash Cymbal"}, {56, "Cowbell"},
    {57, "Crash Cymbal 2"}, {58, "Vibraslap"},
    {59, "Ride Cymbal 2"}, {60, "High Bongo"},
    {61, "Low Bongo"}, {62, "Mute High Conga"},
    {63, "Open High Conga"}, {64, "Low Conga"},
    {65, "High Timbale"}, {66, "Low Timbale"},
    {67, "High Agogo"}, {68, "Low Agogo"},
    {69, "Cabasa"}, {70, "Maracas"},
    {71, "Short Whistle"}, {72, "Long Whistle"},
    {73, "Short Guiro"}, {74, "Long Guiro"},
    {75, "Claves"}, {76, "High Wood Block"},
    {77, "Low Wood Block"}, {78, "Mute Cuica"},
    {79, "Open Cuica"}, {80, "Mute Triangle"},
    {81, "Open Triangle"}, {82, "Shaker"},
    {83, "Jingle Bell"}, {84, "Bell Tree"},
    {85, "Castanets"}, {86, "Mute Surdo"},
    {87, "Open Surdo"}
};

std::string lowercase(std::string text) {
    std::transform(
        text.begin(),
        text.end(),
        text.begin(),
        [](unsigned char character) {
            return static_cast<char>(
                std::tolower(character)
            );
        }
    );
    return text;
}

DrumCategory categoryFor(int note) {
    if (note == 35 || note == 36) {
        return DrumCategory::Kick;
    }
    if (note == 37 || note == 38 ||
        note == 39 || note == 40) {
        return DrumCategory::Snare;
    }
    if (note == 42 || note == 44 || note == 46) {
        return DrumCategory::HiHat;
    }
    if (note == 41 || note == 43 || note == 45 ||
        note == 47 || note == 48 || note == 50) {
        return DrumCategory::Tom;
    }
    if (note == 49 || note == 51 || note == 52 ||
        note == 53 || note == 55 || note == 57 ||
        note == 59) {
        return DrumCategory::Cymbal;
    }
    return DrumCategory::AuxPercussion;
}

bool hasPercussionName(const std::string& name) {
    const std::string lower = lowercase(name);
    constexpr std::array<std::string_view, 7> words = {
        "drum", "drums", "perc", "percussion",
        "kit", "batterie", "rythme"
    };
    for (const std::string_view word : words) {
        if (lower.find(word) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool hasMelodicName(const Track& track) {
    if (hasPercussionName(track.name)) {
        return false;
    }
    const std::string lower =
        lowercase(
            track.name + " " +
            track.gm_instrument_name
        );
    constexpr std::array<std::string_view, 31> words = {
        "piano", "guitar", "bass", "synth",
        "organ", "strings", "string ensemble",
        "violin", "viola", "cello", "harp",
        "brass", "trumpet", "trombone", "tuba",
        "horn", "flute", "oboe", "clarinet",
        "sax", "voice", "vocal", "choir",
        "accordion", "harmonica", "marimba",
        "vibraphone", "xylophone", "celesta",
        "pad", "lead"
    };
    for (const std::string_view word : words) {
        if (lower.find(word) != std::string::npos) {
            return true;
        }
    }
    return !track.programs.empty() &&
           track.gm_instrument_name !=
               "Unknown Instrument" &&
           track.gm_instrument_name !=
               "GM Percussion Kit";
}

bool looksRhythmic(const Track& track) {
    if (track.notes.size() < 4) {
        return false;
    }
    std::map<int, std::size_t> pitchCounts;
    std::map<std::int64_t, std::size_t> durationCounts;
    for (const Note& note : track.notes) {
        if (note.pitch < 35 || note.pitch > 81) {
            return false;
        }
        ++pitchCounts[note.pitch];
        ++durationCounts[note.duration_ticks];
    }
    const std::size_t repeatedDurations =
        std::max_element(
            durationCounts.begin(),
            durationCounts.end(),
            [](const auto& left, const auto& right) {
                return left.second < right.second;
            }
        )->second;
    std::map<std::int64_t, std::size_t> onsetIntervals;
    for (std::size_t index = 1;
         index < track.notes.size();
         ++index) {
        ++onsetIntervals[
            track.notes[index].start_tick -
            track.notes[index - 1].start_tick
        ];
    }
    const double durationRatio =
        static_cast<double>(repeatedDurations) /
        static_cast<double>(track.notes.size());
    const std::size_t repeatedIntervals =
        onsetIntervals.empty()
            ? 0
            : std::max_element(
                onsetIntervals.begin(),
                onsetIntervals.end(),
                [](const auto& left, const auto& right) {
                    return left.second < right.second;
                }
            )->second;
    const double intervalRatio =
        static_cast<double>(repeatedIntervals) /
        static_cast<double>(
            std::max<std::size_t>(
                1,
                track.notes.size() - 1
            )
        );
    bool hasMelodicExpression = false;
    for (const MidiChannelMetadata& channel :
         track.channelMetadata) {
        if (channel.hasPitchBend || channel.hasSustain) {
            hasMelodicExpression = true;
            break;
        }
    }
    return pitchCounts.size() <= 12 &&
           durationRatio >= 0.6 &&
           intervalRatio >= 0.5 &&
           !hasMelodicExpression;
}

} // namespace

bool DrumDetector::isStandardKitProgram(int program) {
    constexpr std::array<int, 9> programs = {
        0, 8, 16, 24, 25, 32, 40, 48, 56
    };
    return std::find(
        programs.begin(),
        programs.end(),
        program
    ) != programs.end();
}

GmPercussionInfo DrumDetector::percussionInfo(int noteNumber) {
    GmPercussionInfo info;
    info.noteNumber = noteNumber;
    const auto found = percussionNames.find(noteNumber);
    if (found != percussionNames.end()) {
        info.name = std::string(found->second);
        info.category = categoryFor(noteNumber);
    }
    return info;
}

SongIR DrumDetector::detect(
    const SongIR& source,
    const std::vector<std::int8_t>& overrides
) {
    SongIR song = source;
    for (Track& track : song.tracks) {
        for (MidiChannelMetadata& channel :
             track.channelMetadata) {
            channel.isDrum = false;
            channel.drumDetectionReason.clear();
        }
        for (Note& note : track.notes) {
            note.is_percussion = false;
        }
        bool detected = false;
        std::string reason;
        const bool explicitMelodic =
            hasMelodicName(track);

        if (std::find(
                track.channels.begin(),
                track.channels.end(),
                9
            ) != track.channels.end() &&
            !explicitMelodic) {
            detected = true;
            reason = "MIDI Ch 10";
        }

        for (MidiChannelMetadata& channel :
             track.channelMetadata) {
            if (channel.channel == 9) {
                if (!explicitMelodic) {
                    channel.isDrum = true;
                    channel.drumDetectionReason =
                        "MIDI Ch 10";
                    detected = true;
                    reason = "MIDI Ch 10";
                } else {
                    channel.drumDetectionReason =
                        "Melodic Instrument Name";
                }
                continue;
            }

            const bool drumBank =
                channel.bankSelectMsb == 120 ||
                channel.bankSelectMsb == 127;
            bool kitProgram = false;
            for (const int program : channel.programs) {
                if (isStandardKitProgram(program)) {
                    kitProgram = true;
                    break;
                }
            }
            const bool hasBankSelection =
                channel.bankSelectMsb >= 0;
            if (drumBank ||
                (hasBankSelection && kitProgram)) {
                if (!explicitMelodic) {
                    channel.isDrum = true;
                    channel.drumDetectionReason =
                        "XG/GS Drum Bank";
                    detected = true;
                    reason = "XG/GS Drum Bank";
                } else {
                    channel.drumDetectionReason =
                        "Melodic Instrument Name";
                }
            }
        }

        if (!detected &&
            (hasPercussionName(track.name) ||
             (!explicitMelodic &&
              looksRhythmic(track)))) {
            detected = true;
            reason = "Track Name / Pitch Heuristic";
            for (MidiChannelMetadata& channel :
                 track.channelMetadata) {
                channel.isDrum = true;
                channel.drumDetectionReason = reason;
            }
        }

        const std::size_t overrideIndex =
            static_cast<std::size_t>(
                std::max(0, track.index)
            );
        if (overrideIndex < overrides.size() &&
            overrides[overrideIndex] != 0) {
            detected = overrides[overrideIndex] > 0;
            if (overrides[overrideIndex] < 0) {
                reason = "Manual Override: Melodic";
            } else {
                reason = "Manual Override: Drum";
            }
            for (MidiChannelMetadata& channel :
                 track.channelMetadata) {
                channel.isDrum = detected;
                channel.drumDetectionReason =
                    reason;
            }
        }

        track.isDrumTrack = detected;
        track.drumDetectionReason = reason;
        if (detected) {
            track.gm_instrument_name = "GM Percussion Kit";
            for (Note& note : track.notes) {
                bool channelDrum =
                    track.channelMetadata.empty() ||
                    note.channel == 9;
                for (const MidiChannelMetadata& channel :
                     track.channelMetadata) {
                    if (channel.channel == note.channel) {
                        channelDrum = channel.isDrum;
                        break;
                    }
                }
                note.is_percussion = channelDrum;
            }
        } else if (explicitMelodic &&
                   track.gm_instrument_name ==
                       "GM Percussion Kit") {
            track.gm_instrument_name =
                track.name.empty()
                    ? "Melodic Instrument"
                    : track.name;
            track.drumDetectionReason =
                "Melodic Instrument Name";
        }
    }
    return song;
}

std::vector<DrumKitPieceUsage> DrumDetector::analyze(
    const SongIR& song
) {
    std::map<int, std::size_t> counts;
    for (const Track& track : song.tracks) {
        for (const Note& note : track.notes) {
            if (note.is_percussion) {
                ++counts[note.pitch];
            }
        }
    }

    std::vector<DrumKitPieceUsage> usage;
    usage.reserve(counts.size());
    for (const auto& [noteNumber, hitCount] : counts) {
        const GmPercussionInfo info =
            percussionInfo(noteNumber);
        usage.push_back({
            noteNumber,
            info.name,
            info.category,
            hitCount,
            0
        });
    }
    return usage;
}

} // namespace midi2spc
