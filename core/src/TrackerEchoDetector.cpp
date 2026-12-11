#include "midi2spc/TrackerEchoDetector.h"

#include "TrackerEffects.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <map>
#include <tuple>
#include <vector>

namespace midi2spc::tracker {
namespace {

// The S-DSP echo delay unit: 15.625 ms per EDL step (as EchoOptimizer uses).
constexpr double kEchoMillisecondsPerEdl = 15.625;
constexpr int kMaxEdl = 15;

struct EchoNote {
    int row = 0;        // row number across the played order list
    int key = 0;        // MIDI key (libxmp note code minus one)
    int sample = -1;    // ir::Song::samples index
    int velocity = 0;   // volume, 0..64
};

struct Candidate {
    int source = 0;
    int echo = 0;
    int lagRows = 0;
    std::size_t matches = 0;
    double matchFraction = 0.0;
    double levelRatio = 0.0;
};

// Effects that set timing or flow. They stay in an echo channel, so the
// module's rows keep their length and jumps.
bool keepsFlow(int code, int param) {
    switch (code) {
        case fx::kSpeed:
        case fx::kS3mSpeed:
        case fx::kS3mBpm:
        case fx::kItBpm:
        case fx::kJump:
        case fx::kBreak:
        case fx::kItBreak:
        case fx::kPattDelay:
            return true;
        case fx::kExtended: {
            const int sub = (param >> 4) & 0x0F;
            return sub == fx::kExPatternLoop || sub == fx::kExPattDelay;
        }
        default:
            return false;
    }
}

// Resolves a note to its sample and the sub-instrument's default volume.
bool resolveSample(
    const ir::Song& song,
    int instrument,
    int key,
    int& sample,
    int& volume
) {
    if (instrument < 0 ||
        instrument >= static_cast<int>(song.instruments.size())) {
        return false;
    }
    const ir::Instrument& inst = song.instruments[static_cast<std::size_t>(instrument)];
    if (key < 0 || key >= static_cast<int>(inst.keymap.size())) {
        return false;
    }
    const ir::KeyMapEntry& entry = inst.keymap[static_cast<std::size_t>(key)];
    if (entry.subInstrument >= inst.subs.size()) {
        return false;
    }
    const ir::SubInstrument& sub = inst.subs[entry.subInstrument];
    if (sub.sampleIndex < 0 ||
        sub.sampleIndex >= static_cast<int>(song.samples.size())) {
        return false;
    }
    sample = sub.sampleIndex;
    volume = sub.defaultVolume;
    return true;
}

// Notes of each pattern channel, in playback order, with their volume at the
// start: the cell's volume column or Cxx when set, else the sample's default.
std::vector<std::vector<EchoNote>> collectNotes(const TrackerModule& module) {
    const ir::Song& song = module.song;
    const int channels = std::max(module.channelCount, 0);
    std::vector<std::vector<EchoNote>> notes(static_cast<std::size_t>(channels));
    std::vector<int> instrument(static_cast<std::size_t>(channels), -1);
    int row = 0;
    for (const int order : module.orders) {
        if (order == 0xFE) {
            continue;   // skip marker
        }
        if (order < 0 || order >= static_cast<int>(module.patterns.size())) {
            break;      // end marker
        }
        const Pattern& pattern = module.patterns[static_cast<std::size_t>(order)];
        for (int r = 0; r < pattern.rows; ++r, ++row) {
            for (int c = 0; c < channels; ++c) {
                const std::size_t index =
                    static_cast<std::size_t>(r) * channels + c;
                if (index >= pattern.cells.size()) {
                    continue;
                }
                const Cell& cell = pattern.cells[index];
                const auto ch = static_cast<std::size_t>(c);
                if (cell.instrument != 0) {
                    instrument[ch] = cell.instrument - 1;
                }
                if (cell.note < 1 || cell.note > 120) {
                    continue;
                }
                const int key = cell.note - 1;
                int sample = -1;
                int defaultVolume = 64;
                if (!resolveSample(song, instrument[ch], key, sample, defaultVolume)) {
                    continue;
                }
                int volume = defaultVolume;
                if (cell.volume != 0) {
                    volume = cell.volume - 1;
                } else if (cell.effect == fx::kVolSet) {
                    volume = cell.effectParam;
                }
                notes[ch].push_back({row, key, sample, volume});
            }
        }
    }
    return notes;
}

double median(std::vector<double> values) {
    std::sort(values.begin(), values.end());
    const std::size_t middle = values.size() / 2;
    return values.size() % 2 == 1
        ? values[middle]
        : (values[middle - 1] + values[middle]) / 2.0;
}

// Best lag for one (source, echo) pair, or nothing when no lag qualifies.
bool bestLag(
    const std::vector<EchoNote>& source,
    const std::vector<EchoNote>& echo,
    const TrackerEchoOptions& options,
    Candidate& out
) {
    std::map<std::tuple<int, int, int>, int> sourceNotes;
    for (const EchoNote& note : source) {
        sourceNotes.try_emplace({note.row, note.key, note.sample}, note.velocity);
    }
    bool found = false;
    for (int lag = options.minLagRows; lag <= options.maxLagRows; ++lag) {
        std::vector<double> ratios;
        for (const EchoNote& note : echo) {
            const auto match = sourceNotes.find({note.row - lag, note.key, note.sample});
            if (match == sourceNotes.end() || match->second <= 0 || note.velocity <= 0) {
                continue;
            }
            ratios.push_back(static_cast<double>(note.velocity) / match->second);
        }
        if (ratios.size() < options.minMatchedNotes) {
            continue;
        }
        const double fraction =
            static_cast<double>(ratios.size()) / static_cast<double>(echo.size());
        if (fraction < options.minMatchFraction) {
            continue;
        }
        const double level = median(ratios);
        if (level < options.minLevelRatio || level > options.maxLevelRatio) {
            continue;
        }
        if (!found || fraction > out.matchFraction) {
            out.lagRows = lag;
            out.matches = ratios.size();
            out.matchFraction = fraction;
            out.levelRatio = level;
            found = true;
        }
    }
    return found;
}

// Removes an echo channel's note content from every pattern row. Flow effects
// stay in place.
void clearChannel(TrackerModule& module, int channel) {
    const int channels = module.channelCount;
    for (Pattern& pattern : module.patterns) {
        for (int row = 0; row < pattern.rows; ++row) {
            const std::size_t index = static_cast<std::size_t>(row) * channels + channel;
            if (index >= pattern.cells.size()) {
                continue;
            }
            Cell& cell = pattern.cells[index];
            cell.note = 0;
            cell.instrument = 0;
            cell.volume = 0;
            cell.volumeEffect = 0;
            cell.volumeEffectParam = 0;
            if (!keepsFlow(cell.effect, cell.effectParam)) {
                cell.effect = 0;
                cell.effectParam = 0;
            }
        }
    }
}

} // namespace

TrackerEchoDetection detectTrackerEchoChannels(
    TrackerModule& module,
    const TrackerEchoOptions& options
) {
    TrackerEchoDetection detection;
    const int channels = module.channelCount;
    if (channels < 2) {
        return detection;
    }
    const auto notes = collectNotes(module);
    const auto minimum = options.minMatchedNotes;

    std::vector<Candidate> candidates;
    for (int source = 0; source < channels; ++source) {
        const auto& sourceNotes = notes[static_cast<std::size_t>(source)];
        if (sourceNotes.size() < minimum) {
            continue;
        }
        for (int echo = 0; echo < channels; ++echo) {
            if (echo == source) {
                continue;
            }
            const auto& echoNotes = notes[static_cast<std::size_t>(echo)];
            if (echoNotes.size() < minimum) {
                continue;
            }
            Candidate candidate;
            candidate.source = source;
            candidate.echo = echo;
            if (bestLag(sourceNotes, echoNotes, options, candidate)) {
                candidates.push_back(candidate);
            }
        }
    }

    // Strongest matches first. An echo cannot itself be a source, and a source
    // cannot be an echo, so chains do not form.
    std::sort(
        candidates.begin(),
        candidates.end(),
        [](const Candidate& left, const Candidate& right) {
            if (left.matchFraction != right.matchFraction) {
                return left.matchFraction > right.matchFraction;
            }
            if (left.matches != right.matches) {
                return left.matches > right.matches;
            }
            if (left.source != right.source) {
                return left.source < right.source;
            }
            return left.echo < right.echo;
        }
    );

    std::set<int> sources;
    std::set<int> echoes;
    std::vector<Candidate> accepted;
    for (const Candidate& candidate : candidates) {
        if (echoes.count(candidate.echo) != 0 ||
            sources.count(candidate.echo) != 0 ||
            echoes.count(candidate.source) != 0) {
            continue;
        }
        echoes.insert(candidate.echo);
        sources.insert(candidate.source);
        accepted.push_back(candidate);
    }
    if (accepted.empty()) {
        return detection;
    }

    // One delay for the S-DSP echo: the lag that matches the most notes.
    std::map<int, std::size_t> matchesByLag;
    for (const Candidate& candidate : accepted) {
        matchesByLag[candidate.lagRows] += candidate.matches;
    }
    int dominantLag = accepted.front().lagRows;
    std::size_t best = 0;
    for (const auto& [lag, matches] : matchesByLag) {
        if (matches > best) {
            best = matches;
            dominantLag = lag;
        }
    }

    const double bpm =
        module.song.tempo.empty() ? 125.0 : module.song.tempo.front().bpm;
    const int speed = module.initialSpeed > 0 ? module.initialSpeed : 6;
    // One tracker tick lasts 2500 / BPM milliseconds.
    const double rowMilliseconds = speed * 2'500.0 / bpm;
    const double delayMilliseconds = dominantLag * rowMilliseconds;
    const int edl = std::clamp(
        static_cast<int>(std::ceil(delayMilliseconds / kEchoMillisecondsPerEdl)),
        1,
        kMaxEdl
    );
    double levelTotal = 0.0;
    for (const Candidate& candidate : accepted) {
        levelTotal += candidate.levelRatio;
    }
    const double averageLevel = levelTotal / static_cast<double>(accepted.size());
    const int evol = std::clamp(
        static_cast<int>(std::lround(averageLevel * 127.0)),
        1,
        127
    );

    detection.hint.active = true;
    detection.hint.edl = edl;
    detection.hint.evol = evol;
    detection.hint.efb = std::clamp(
        static_cast<int>(std::lround(evol * 0.75)),
        1,
        127
    );
    for (const Candidate& candidate : accepted) {
        EchoLinkHint link;
        link.sourceChannel = candidate.source;
        link.echoChannel = candidate.echo;
        link.lagRows = candidate.lagRows;
        link.delayMilliseconds = candidate.lagRows * rowMilliseconds;
        link.levelRatio = candidate.levelRatio;
        link.matchedNotes = candidate.matches;
        link.matchFraction = candidate.matchFraction;
        detection.hint.links.push_back(link);
    }

    detection.echoChannels = echoes;
    detection.sendChannels = sources;
    for (const int channel : echoes) {
        clearChannel(module, channel);
    }
    return detection;
}

} // namespace midi2spc::tracker
