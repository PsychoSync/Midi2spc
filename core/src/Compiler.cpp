#include "midi2spc/Compiler.h"

#include "midi2spc/ChannelPacker.h"
#include "midi2spc/ChordMerger.h"
#include "midi2spc/DrumBaker.h"
#include "midi2spc/EchoOptimizer.h"
#include "midi2spc/DrumDetector.h"
#include "midi2spc/ProceduralSynth.h"
#include "midi2spc/SongSplitter.h"
#include "midi2spc/SoundFontBank.h"

#include <chrono>
#include <filesystem>
#include <algorithm>
#include <functional>
#include <iterator>
#include <optional>
#include <set>
#include <utility>

namespace midi2spc {
namespace {

double elapsedMilliseconds(
    const std::chrono::steady_clock::time_point& start
) {
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start
    ).count();
}

SongIR mergeConfiguredTracks(
    SongIR song,
    const OptimizerConfig& config
) {
    if (config.mergedTrackTargets.empty()) {
        return song;
    }
    std::map<int, std::size_t> positions;
    for (std::size_t index = 0;
         index < song.tracks.size();
         ++index) {
        positions.emplace(
            song.tracks[index].index,
            index
        );
    }
    std::set<int> removed;
    std::map<int, std::vector<std::string>> names;
    for (const auto& [source, target] :
         config.mergedTrackTargets) {
        const auto enabled = [&](int index) {
            if (config.enabledTracks.empty()) {
                return true;
            }
            return index >= 0 &&
                   static_cast<std::size_t>(
                       index
                   ) <
                       config.enabledTracks.size() &&
                   config.enabledTracks[
                       static_cast<std::size_t>(
                           index
                       )
                   ];
        };
        if (source == target ||
            !positions.contains(source) ||
            !positions.contains(target) ||
            !enabled(source) ||
            !enabled(target)) {
            continue;
        }
        Track& targetTrack =
            song.tracks[positions.at(target)];
        Track& sourceTrack =
            song.tracks[positions.at(source)];
        targetTrack.notes.insert(
            targetTrack.notes.end(),
            std::make_move_iterator(
                sourceTrack.notes.begin()
            ),
            std::make_move_iterator(
                sourceTrack.notes.end()
            )
        );
        targetTrack.channels.insert(
            targetTrack.channels.end(),
            sourceTrack.channels.begin(),
            sourceTrack.channels.end()
        );
        targetTrack.programs.insert(
            targetTrack.programs.end(),
            sourceTrack.programs.begin(),
            sourceTrack.programs.end()
        );
        targetTrack.hasPitchBend |=
            sourceTrack.hasPitchBend;
        targetTrack.hasSustain |=
            sourceTrack.hasSustain;
        targetTrack.controllerEventCount +=
            sourceTrack.controllerEventCount;
        names[target].push_back(
            sourceTrack.name
        );
        removed.insert(source);
    }
    for (auto& [target, mergedNames] : names) {
        if (!positions.contains(target)) {
            continue;
        }
        Track& targetTrack =
            song.tracks[positions.at(target)];
        std::sort(
            targetTrack.channels.begin(),
            targetTrack.channels.end()
        );
        targetTrack.channels.erase(
            std::unique(
                targetTrack.channels.begin(),
                targetTrack.channels.end()
            ),
            targetTrack.channels.end()
        );
        std::sort(
            targetTrack.programs.begin(),
            targetTrack.programs.end()
        );
        targetTrack.programs.erase(
            std::unique(
                targetTrack.programs.begin(),
                targetTrack.programs.end()
            ),
            targetTrack.programs.end()
        );
        targetTrack.name += " + " +
            std::to_string(mergedNames.size()) +
            " merged track" +
            (mergedNames.size() == 1 ? "" : "s");
        if (std::any_of(
                config.mergedTrackTargets.begin(),
                config.mergedTrackTargets.end(),
                [&](const auto& pair) {
                    return pair.second == target;
                }
            )) {
            targetTrack.gm_instrument_name =
                "Merged Track";
        }
    }
    std::erase_if(
        song.tracks,
        [&](const Track& track) {
            return removed.contains(track.index);
        }
    );
    for (ControllerEvent& event :
         song.controller_events) {
        const auto found =
            config.mergedTrackTargets.find(
                event.track
            );
        if (found !=
            config.mergedTrackTargets.end()) {
            event.track = found->second;
        }
    }
    for (SustainSpan& span :
         song.sustain_spans) {
        const auto found =
            config.mergedTrackTargets.find(
                span.track
            );
        if (found !=
            config.mergedTrackTargets.end()) {
            span.track = found->second;
        }
    }
    return song;
}

// Whether a track or drum assignment can play. A SoundFont sample needs a
// SoundFont conversion and an index the font has; otherwise the note keeps
// its automatic sample.
bool assignmentUsable(
    const OptimizerConfig& config,
    const std::string& path
) {
    if (!isSoundFontSamplePath(path)) {
        return true;
    }
    if (!config.useSoundFontForSpc ||
        config.useUniversalPlaceholderBrr) {
        return false;
    }
    const std::optional<SoundFontSampleAssignment> assignment =
        parseSoundFontSamplePath(path);
    if (!assignment) {
        return false;
    }
    try {
        const std::shared_ptr<const SoundFontBank> soundFont =
            cachedSoundFont(config.soundFontPath);
        return soundFont != nullptr &&
               static_cast<std::size_t>(assignment->sampleIndex) <
                   soundFont->sampleHeaders().size();
    } catch (const std::exception&) {
        return false;
    }
}

} // namespace

std::vector<std::string> trackMergeConflictWarnings(
    const SongIR& song,
    const std::vector<int>& trackIndices
) {
    std::set<int> selected(
        trackIndices.begin(),
        trackIndices.end()
    );
    std::vector<std::string> warnings;
    bool pitch = false;
    bool sustain = false;
    bool continuous = false;
    bool mixedTypes = false;
    std::optional<bool> drumType;
    for (const Track& track : song.tracks) {
        if (!selected.contains(track.index)) {
            continue;
        }
        pitch |= track.hasPitchBend;
        sustain |= track.hasSustain;
        continuous |=
            track.controllerEventCount > 0;
        if (drumType.has_value()) {
            mixedTypes |=
                *drumType != track.isDrumTrack;
        } else {
            drumType = track.isDrumTrack;
        }
    }
    if (pitch) {
        warnings.push_back(
            "Pitch bend / portamento automation may overlap "
            "or be reassigned on the merged channel"
        );
    }
    if (sustain) {
        warnings.push_back(
            "Sustain pedal spans from separate tracks may interact "
            "after merging"
        );
    }
    if (continuous) {
        warnings.push_back(
            "Pan, volume, expression, and other continuous-controller "
            "automation may be combined and compete"
        );
    }
    if (mixedTypes) {
        warnings.push_back(
            "The selection mixes drum and melodic tracks; percussion "
            "sample identity and channel behavior may change"
        );
    }
    return warnings;
}

Compiler::Compiler(SampleBank sampleBank)
    : sampleBank_(
          std::make_shared<const SampleBank>(
              std::move(sampleBank)
          )
      ) {}

Compiler::Compiler(
    std::shared_ptr<const SampleBank> sampleBank
)
    : sampleBank_(std::move(sampleBank)) {}

CompilationResult Compiler::compile(
    const SongIR& song,
    const OptimizerConfig& config
) const {
    SpcMetadata metadata;
    if (!song.source_path.empty()) {
        metadata.title =
            std::filesystem::path(song.source_path)
                .stem()
                .string();
    } else {
        metadata.title = "Untitled";
    }
    return compile(song, config, metadata);
}

CompilationResult Compiler::compile(
    const SongIR& song,
    const OptimizerConfig& config,
    const SpcMetadata& metadata
) const {
    if (config.proceduralFallback &&
        !config.proceduralSubstitution) {
        OptimizerConfig plain = config;
        plain.proceduralFallback = false;
        CompilationResult first =
            compile(song, plain, metadata);
        if (!first.exceedsAramBudget) {
            return first;
        }
        OptimizerConfig substituted = config;
        substituted.proceduralSubstitution = true;
        return compile(song, substituted, metadata);
    }
    if (config.isolatedPartStartTick >= 0 &&
        config.isolatedPartEndTick >
            config.isolatedPartStartTick) {
        OptimizerConfig isolatedConfig =
            config;
        isolatedConfig.splitIntoParts = false;
        isolatedConfig.isolatedPartStartTick =
            -1;
        isolatedConfig.isolatedPartEndTick =
            -1;
        return compile(
            SongSplitter::slice(
                song,
                {
                    config.isolatedPartStartTick,
                    config.isolatedPartEndTick
                }
            ),
            isolatedConfig,
            metadata
        );
    }

    CompilationResult result;
    // Drum detection reads MIDI channel and track structure, so tracker
    // channels are used as they are.
    if (song.source_format == ir::SourceFormat::Midi) {
        result.sourceSong =
            DrumDetector::detect(
                song,
                config.drumTrackOverrides
            );
        result.drumKit =
            DrumDetector::analyze(result.sourceSong);
    } else {
        result.sourceSong = song;
    }
    SongIR enabledSong = result.sourceSong;
    std::map<std::string, bool> usableAssignments;
    const auto usable = [&](const std::string& path) {
        const auto [found, inserted] =
            usableAssignments.try_emplace(path, false);
        if (inserted) {
            found->second = assignmentUsable(config, path);
        }
        return found->second;
    };
    for (Track& track : enabledSong.tracks) {
        std::erase_if(track.notes, [&](const Note& note) {
            return note.is_percussion ? config.disablePercussionNotes : config.disableMelodicNotes;
        });
        if (config.autoAssignBundledSamples &&
            enabledSong.source_format == ir::SourceFormat::Midi &&
            !track.isDrumTrack) {
            int preferredPitch = 60;
            if (!track.notes.empty()) {
                std::vector<int> pitches;
                pitches.reserve(
                    track.notes.size()
                );
                for (const Note& note :
                     track.notes) {
                    pitches.push_back(
                        note.pitch
                    );
                }
                std::sort(
                    pitches.begin(),
                    pitches.end()
                );
                preferredPitch =
                    pitches[
                        pitches.size() / 2
                    ];
            }
            const std::optional<std::string>
                automatic =
                    sampleBank_
                        ->bestAddmusicKMatch(
                            track.name + " " +
                                track
                                    .gm_instrument_name,
                            track.programs.empty()
                                ? -1
                                : track.programs.front(),
                            preferredPitch
                        );
            if (automatic.has_value()) {
                for (Note& note : track.notes) {
                    note.bundled_sample_path =
                        *automatic;
                }
            }
        }
        const auto assignment =
            config.trackSampleAssignments.find(track.index);
        if (assignment !=
                config.trackSampleAssignments.end() &&
            usable(assignment->second)) {
            for (Note& note : track.notes) {
                note.bundled_sample_path =
                    assignment->second;
            }
        }
        if (config.proceduralSubstitution &&
            config.useSoundFontForSpc &&
            !track.isDrumTrack) {
            for (Note& note : track.notes) {
                if (note.is_percussion ||
                    !note.bundled_sample_path.empty() ||
                    findProceduralProgram(
                        note.gm_program
                    ) == nullptr) {
                    continue;
                }
                note.bundled_sample_path =
                    proceduralSamplePath(note.gm_program);
            }
        }
        const auto octaveOffset =
            config.trackOctaveOffsets.find(
                track.index
            );
        if (octaveOffset !=
            config.trackOctaveOffsets.end()) {
            const int semitones =
                octaveOffset->second * 12;
            for (Note& note : track.notes) {
                if (note.is_percussion) {
                    continue;
                }
                note.pitch = std::clamp(
                    note.pitch + semitones,
                    0,
                    127
                );
            }
        }
        if (config.enableDynamicSampleOctaves) {
            for (Note& note : track.notes) {
                if (note.is_percussion ||
                    note.bundled_sample_path.empty() ||
                    isSoundFontSamplePath(note.bundled_sample_path)) {
                    continue;
                }
                const std::optional<std::string>
                    variant =
                        sampleBank_->octaveVariant(
                            note.bundled_sample_path,
                            note.pitch
                        );
                if (variant.has_value()) {
                    note.bundled_sample_path =
                        *variant;
                }
            }
        }
    }
    for (Track& track : enabledSong.tracks) {
        for (Note& note : track.notes) {
            if (!note.is_percussion) {
                continue;
            }
            const auto assignment =
                config.drumSampleAssignments.find(
                    note.pitch
                );
            if (assignment !=
                    config.drumSampleAssignments.end() &&
                usable(assignment->second)) {
                note.bundled_sample_path =
                    assignment->second;
            } else if (
                config.autoAssignBundledSamples &&
                enabledSong.source_format == ir::SourceFormat::Midi
            ) {
                const auto automatic =
                    sampleBank_->bestDrumSample(
                        note.pitch,
                        DrumDetector::
                            percussionInfo(
                                note.pitch
                            ).name
                    );
                if (automatic.has_value()) {
                    note.bundled_sample_path =
                        *automatic;
                }
            }
        }
    }
    enabledSong =
        mergeConfiguredTracks(
            std::move(enabledSong),
            config
        );
    if (config.removeEmptyTracks) {
        enabledSong.tracks.erase(
            std::remove_if(
                enabledSong.tracks.begin(),
                enabledSong.tracks.end(),
                [](const Track& track) {
                    return track.notes.empty();
                }
            ),
            enabledSong.tracks.end()
        );
    }
    if (!config.enabledTracks.empty()) {
        enabledSong.tracks.erase(
            std::remove_if(
                enabledSong.tracks.begin(),
                enabledSong.tracks.end(),
                [&](const Track& track) {
                    const std::size_t index =
                        static_cast<std::size_t>(
                            std::max(0, track.index)
                        );
                    return index >= config.enabledTracks.size() ||
                           !config.enabledTracks[index];
                }
            ),
            enabledSong.tracks.end()
        );
    }
    if (!config.mutedDrumNotes.empty()) {
        for (Track& track : enabledSong.tracks) {
            track.notes.erase(
                std::remove_if(
                    track.notes.begin(),
                    track.notes.end(),
                    [&](const Note& note) {
                        return note.is_percussion &&
                               config.mutedDrumNotes.contains(
                                   static_cast<std::uint8_t>(
                                       note.pitch
                                   )
                               );
                    }
                ),
                track.notes.end()
            );
        }
    }
    result.originalPolyphony =
        calculatePolyphony(enabledSong);
    std::erase_if(
        enabledSong.controller_events,
        [&](const ControllerEvent& event) {
            if (config.enabledTracks.empty()) {
                return false;
            }
            const std::size_t index =
                static_cast<std::size_t>(
                    std::max(0, event.track)
                );
            return index >=
                       config.enabledTracks.size() ||
                   !config.enabledTracks[index];
        }
    );
    std::erase_if(
        enabledSong.controller_events,
        [&](const ControllerEvent& event) {
            const auto track =
                config.disabledTrackEffects.find(
                    event.track
                );
            if (track ==
                config.disabledTrackEffects.end()) {
                return false;
            }
            const int effectId =
                event.pitchBend
                    ? 128
                    : event.controller;
            return track->second.contains(
                effectId
            );
        }
    );
    std::erase_if(
        enabledSong.sustain_spans,
        [&](const SustainSpan& span) {
            const auto track =
                config.disabledTrackEffects.find(
                    span.track
                );
            return track !=
                       config
                           .disabledTrackEffects
                           .end() &&
                   track->second.contains(64);
        }
    );

    auto phase = std::chrono::steady_clock::now();
    // Chord merging assumes MIDI track structure. Tracker channels keep their
    // own per-channel pitch and volume effects, so they skip it.
    ChordMergeResult merged;
    if (enabledSong.source_format == ir::SourceFormat::Midi) {
        merged = ChordMerger(config).merge(enabledSong);
    } else {
        merged.song = enabledSong;
    }
    result.chordMergeMilliseconds =
        elapsedMilliseconds(phase);
    // Drum baking mixes the bundled drum samples, so it applies to MIDI only.
    if (merged.song.source_format == ir::SourceFormat::Midi) {
        DrumBakeResult drumBake =
            DrumBaker(config, sampleBank_.get()).bake(
                merged.song,
                static_cast<int>(merged.recipes.size())
            );
        merged.song = std::move(drumBake.song);
        merged.recipes.insert(
            merged.recipes.end(),
            drumBake.recipes.begin(),
            drumBake.recipes.end()
        );
        merged.aramBudget.brr_sample_pool +=
            drumBake.report.bakedBytes;
        result.drumBaking = std::move(drumBake.report);
    }
    result.mergedSamples = merged.recipes;
    phase = std::chrono::steady_clock::now();
    result.echo =
        EchoOptimizer(config).optimize(
            merged.song,
            merged.aramBudget
        );
    result.echoOptimizationMilliseconds =
        elapsedMilliseconds(phase);
    phase = std::chrono::steady_clock::now();
    result.channelPacking =
        ChannelPacker(config).pack(result.echo.song);
    result.channelPackingMilliseconds =
        elapsedMilliseconds(phase);
    phase = std::chrono::steady_clock::now();
    result.voiceAllocation =
        VoiceAllocator(
            config,
            cachedSoundFont(
                config.useSoundFontForSpc
                    ? config.soundFontPath
                    : std::string()
            )
        ).allocate(result.channelPacking.song);
    result.voiceAllocationMilliseconds =
        elapsedMilliseconds(phase);
    result.optimizedSong =
        result.voiceAllocation.song;
    result.compactedPolyphony =
        calculatePolyphony(result.optimizedSong);

    if (!result.voiceAllocation.allocations.empty()) {
        phase = std::chrono::steady_clock::now();
        AllocatedScore score;
        score.song = result.optimizedSong;
        score.allocations =
            result.voiceAllocation.allocations;
        score.recipes = result.mergedSamples;
        score.echoParameters = result.echo.parameters;
        score.aramBudget = result.echo.aramBudget;
        result.spc =
            SpcCompiler(config, sampleBank_)
                .compile(score, metadata);
        result.spcCompilationMilliseconds =
            elapsedMilliseconds(phase);
    } else {
        result.spc.blockers.push_back(
            "The enabled tracks contain no allocatable notes"
        );
    }
    result.exceedsAramBudget =
        result.spc.exceedsAramBudget;
    result.exceedsMaxSampleCount =
        result.spc.exceedsMaxSampleCount;
    result.canExportSpc =
        result.spc.validSpcImage;
    result.validationWarnings =
        result.spc.warnings;
    result.blockerReasons =
        result.spc.blockers;

    if (config.splitIntoParts) {
        OptimizerConfig partConfig = config;
        partConfig.splitIntoParts = false;
        std::vector<SongSplitRange> ranges =
            config.splitMode ==
                    SplitMode::AutoCapacity
                ? std::vector<
                      SongSplitRange
                  >{}
                : SongSplitter::ranges(
                      result.sourceSong,
                      config
                  );
        if (config.splitMode ==
            SplitMode::AutoCapacity) {
            std::function<void(
                SongSplitRange,
                int
            )> splitToFit =
                [&](SongSplitRange range,
                    int depth) {
                    const CompilationResult part =
                        compile(
                            SongSplitter::slice(
                                result.sourceSong,
                                range
                            ),
                            partConfig,
                            metadata
                        );
                    if (part.canExportSpc ||
                        depth >= 16 ||
                        range.endTick -
                                range.startTick <=
                            std::max<std::int64_t>(
                                1,
                                result.sourceSong
                                    .ticks_per_quarter_note /
                                4
                            )) {
                        ranges.push_back(
                            range
                        );
                        return;
                    }
                    const std::int64_t middle =
                        range.startTick +
                        (range.endTick -
                         range.startTick) / 2;
                    splitToFit(
                        {
                            range.startTick,
                            middle,
                            range.startSeconds,
                            range.startSeconds +
                                (range.endSeconds -
                                 range.startSeconds) *
                                    0.5,
                            range.startBar,
                            (range.startBar +
                             range.endBar) / 2
                        },
                        depth + 1
                    );
                    splitToFit(
                        {
                            middle,
                            range.endTick,
                            range.startSeconds +
                                (range.endSeconds -
                                 range.startSeconds) *
                                    0.5,
                            range.endSeconds,
                            (range.startBar +
                             range.endBar) / 2,
                            range.endBar
                        },
                        depth + 1
                    );
                };
            OptimizerConfig wholeRangeConfig =
                config;
            wholeRangeConfig.splitPartCount = 1;
            wholeRangeConfig.splitMode =
                SplitMode::EqualParts;
            const auto wholeRange =
                SongSplitter::ranges(
                    result.sourceSong,
                    wholeRangeConfig
                );
            if (!wholeRange.empty()) {
                splitToFit(
                    wholeRange.front(),
                    0
                );
            }
        }
        result.splitParts.reserve(ranges.size());
        for (std::size_t index = 0;
             index < ranges.size();
             ++index) {
            const SongSplitRange& range =
                ranges[index];
            SpcMetadata partMetadata = metadata;
            partMetadata.title +=
                " - Part " +
                std::to_string(index + 1);
            const CompilationResult part =
                compile(
                    SongSplitter::slice(
                        result.sourceSong,
                        range
                    ),
                    partConfig,
                    partMetadata
                );
            result.splitParts.push_back({
                static_cast<int>(index + 1),
                range.startTick,
                range.endTick,
                range.startSeconds,
                range.endSeconds,
                range.startBar,
                range.endBar,
                part.spc.aramBudget,
                part.spc.sampleCount,
                part.canExportSpc,
                part.spc
            });
        }
    }
    return result;
}

} // namespace midi2spc
