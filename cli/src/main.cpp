#include "midi2spc/IrLowering.h"
#include "midi2spc/SongIR.h"
#include "midi2spc/SongLoader.h"
#include "midi2spc/Compiler.h"
#include "midi2spc/DrumBaker.h"
#include "midi2spc/DrumDetector.h"
#include "midi2spc/PreviewSegments.h"
#include "midi2spc/SongSplitter.h"
#include "midi2spc/BrrCodec.h"
#include "midi2spc/SoundFontBank.h"
#include "midi2spc/SoundFontCache.h"
#include "midi2spc/TrackerCompile.h"
#include "midi2spc/TrackerLoader.h"
#include "midi2spc/TrackerSampleDownsampling.h"
#include "midi2spc/TrackerSamplePipeline.h"
#include "midi2spc/TrackerUnroller.h"

#include "spc.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <vector>

namespace {

// Optimizer switches for testing: each one turns a single feature off or on
// on top of the defaults, so its effect can be measured on its own.
struct CliOverrides {
    bool noHardwareNoise = false;
    // Set by --smart-trim: trims one-shots at this level. Off when absent.
    std::optional<midi2spc::SmartTrimLevel> smartTrim;
    bool autoBundledSamples = false;
    bool proceduralFallback = false;
    bool allVoices = false;
    bool noNormalize = false;
    bool barebones = false;
    bool perVoiceSequence = false;
    bool firstLayerOnly = false;
    // Size samples without encoding them (the analysis path).
    bool deferEncode = false;
    // Set by --tracker-min-rate: the lowest rate tracker samples may drop to.
    std::optional<midi2spc::TrackerSampleDownsampling> trackerDownsampling;
    bool bakeDrums = false;
    // Negative when --drum-bake-budget was not given.
    long long drumBakeBudget = -1;
    std::string cacheDirectory;
    // "<midi key>:<octaves>" or "all:<octaves>", applied per song.
    std::vector<std::string> drumOctaveSpecs;
};

CliOverrides cliOverrides;

// The bundled BRR pack, which drum baking needs for real drum lengths and
// PCM. Loaded once and shared.
std::shared_ptr<const midi2spc::SampleBank> bundledPackBank() {
    static const std::shared_ptr<const midi2spc::SampleBank> bank = [] {
        auto loaded = std::make_shared<midi2spc::SampleBank>();
        loaded->loadAddmusicKPack(
            std::filesystem::current_path() /
            "gui/Resources/BRR_samples_pack"
        );
        return std::static_pointer_cast<const midi2spc::SampleBank>(loaded);
    }();
    return bank;
}

// Runs the SoundFont conversion behind --convert-soundfont and prints
// progress on one line.
int runConvertSoundFont(
    const std::string& fontPath,
    const std::string& cacheRoot,
    const midi2spc::SoundFontConversionOptions& options
) {
    const midi2spc::SoundFontBank bank(fontPath);
    const midi2spc::SoundFontConversionSummary summary =
        midi2spc::convertSoundFont(
            bank,
            cacheRoot,
            options,
            [](const midi2spc::SoundFontConversionProgress& progress) {
                std::cout << "\r  converted " << progress.done << " / "
                          << progress.total << std::flush;
            }
        );
    std::cout << "\nCache " << summary.directory << '\n'
              << "  entries=" << summary.entries
              << " written=" << summary.written
              << " reused=" << summary.reused
              << " bytes=" << summary.bytes
              << " seconds=" << std::fixed << std::setprecision(1)
              << summary.seconds
              << (summary.cancelled ? " (cancelled)" : "") << '\n';
    return 0;
}

void applyCliOverrides(midi2spc::OptimizerConfig& config) {
    if (!cliOverrides.cacheDirectory.empty()) {
        config.soundFontCacheDirectory = cliOverrides.cacheDirectory;
    }
    if (cliOverrides.deferEncode) {
        config.deferSampleEncoding = true;
    }
    if (cliOverrides.noHardwareNoise) {
        config.useHardwareNoise = false;
    }
    if (cliOverrides.smartTrim) {
        config.smartSampleTrim = true;
        config.smartSampleTrimLevel = *cliOverrides.smartTrim;
    }
    if (cliOverrides.autoBundledSamples) {
        config.autoAssignBundledSamples = true;
    }
    if (cliOverrides.proceduralFallback) {
        config.proceduralFallback = true;
    }
    if (cliOverrides.allVoices) {
        config.useAllAvailableVoices = true;
    }
    if (cliOverrides.noNormalize) {
        config.normalizeMixPeak = false;
    }
    if (cliOverrides.trackerDownsampling) {
        config.trackerSampleDownsampling = *cliOverrides.trackerDownsampling;
    }
    if (cliOverrides.perVoiceSequence) {
        config.perVoiceSequences = true;
    }
    if (cliOverrides.barebones) {
        midi2spc::disableOptionalOptimizations(config);
    }
    if (cliOverrides.firstLayerOnly) {
        config.playAllSoundFontLayers = false;
    }
    if (cliOverrides.bakeDrums) {
        config.enableDrumBaking = true;
    }
    if (cliOverrides.drumBakeBudget >= 0) {
        config.drumBakeBudgetBytes = static_cast<std::uint32_t>(
            cliOverrides.drumBakeBudget
        );
    }
}

// Applies --drum-octave specs. "all" covers every percussion note in the song.
void applyDrumOctaveSpecs(
    midi2spc::OptimizerConfig& config,
    const midi2spc::SongIR& song
) {
    for (const std::string& spec : cliOverrides.drumOctaveSpecs) {
        const std::size_t colon = spec.find(':');
        if (colon == std::string::npos) {
            throw std::runtime_error(
                "--drum-octave needs <midi key>:<octaves> or all:<octaves>: " +
                spec
            );
        }
        const std::string key = spec.substr(0, colon);
        const int octaves = std::clamp(
            std::atoi(spec.c_str() + colon + 1),
            -4,
            4
        );
        if (key == "all") {
            for (const midi2spc::Track& track : song.tracks) {
                for (const midi2spc::Note& note : track.notes) {
                    if (note.is_percussion) {
                        config.drumOctaveOffsets[note.pitch] = octaves;
                    }
                }
            }
        } else {
            config.drumOctaveOffsets[std::atoi(key.c_str())] = octaves;
        }
    }
}

// Baking needs a bundled sample for every drum piece. Assigns the same
// sample the automatic drum assignment would, without touching melodic
// tracks the way autoAssignBundledSamples does.
void assignDrumSamplesForBaking(
    midi2spc::OptimizerConfig& config,
    const midi2spc::SongIR& song
) {
    midi2spc::assignBundledDrumSamplesForBaking(
        config,
        song,
        *bundledPackBank()
    );
}

std::string trackerNoteLabel(std::uint8_t note);

// Prints how a tracker module's samples are conditioned for the BRR encoder:
// the entries after dedupe, each sample's entry and tuning, and the 9xx
// offset aliases.
int runDumpTrackerSamples(const std::string& path) {
    try {
        const midi2spc::tracker::TrackerModule module =
            midi2spc::tracker::loadTrackerModule(path);
        const midi2spc::tracker::TrackerSamplePlan plan =
            midi2spc::tracker::buildTrackerSamplePlan(module);
        const midi2spc::tracker::SamplePlanStats& stats = plan.stats;

        std::cout << "Used samples: " << stats.usedSamples
                  << ", entries after dedupe: " << stats.uniqueSamples << '\n'
                  << "Raw PCM: " << stats.rawBytes << " bytes, BRR estimate: "
                  << stats.brrBytes << " bytes\n"
                  << "Ping-pong loops unrolled: " << stats.pingPongUnrolled
                  << ", downsampled entries: " << stats.downsampled << '\n'
                  << "9xx aliases: " << stats.offsetAliases
                  << ", offsets past the sample: " << stats.offsetsPastEnd
                  << "\n\nEntries:\n";
        for (std::size_t index = 0; index < plan.entries.size(); ++index) {
            const midi2spc::EmbeddedSample& entry = plan.entries[index];
            std::cout << "  " << index << ": " << entry.pcm.size()
                      << " frames at " << entry.sampleRate << " Hz";
            if (entry.loop) {
                const std::uint32_t length = entry.loopEnd - entry.loopStart;
                std::cout << ", loop " << entry.loopStart << "-"
                          << entry.loopEnd << " (" << length << " frames, "
                          << ((entry.loopStart % 16 == 0 && length % 16 == 0)
                                  ? "block aligned"
                                  : "NOT ALIGNED")
                          << "), stretch " << std::fixed
                          << std::setprecision(3) << entry.fineCents
                          << " cents" << std::defaultfloat;
            } else {
                std::cout << ", one-shot";
            }
            std::cout << '\n';
        }

        std::cout << "\nSamples:\n";
        for (std::size_t index = 0; index < plan.slots.size(); ++index) {
            const midi2spc::tracker::SampleSlot& slot = plan.slots[index];
            if (slot.entry < 0) {
                continue;
            }
            std::cout << "  " << index + 1 << " \""
                      << module.song.samples[index].name << "\": entry "
                      << slot.entry << ", tuning " << std::fixed
                      << std::setprecision(3) << slot.cents << " cents, pad "
                      << slot.leadingPadFrames << " frames, highest note "
                      << trackerNoteLabel(static_cast<std::uint8_t>(
                             slot.playedKeyMax + 1))
                      << std::defaultfloat << '\n';
        }

        if (!plan.offsetAliases.empty()) {
            std::cout << "\n9xx aliases:\n";
            for (const auto& [key, alias] : plan.offsetAliases) {
                std::cout << "  sample " << key.first + 1 << ", offset "
                          << std::hex << std::uppercase << key.second
                          << std::dec << " -> " << alias.path << '\n';
            }
        }
    } catch (const std::exception& error) {
        std::cerr << "Tracker error: " << error.what() << '\n';
        return 1;
    }
    return 0;
}

std::string unsupportedEffectLabel(int key) {
    std::ostringstream label;
    label << std::hex << std::uppercase;
    if (key >= 0x100) {
        label << "E" << (key & 0xFF) << "x";
    } else {
        label << "0x" << key;
    }
    return label.str();
}

// Prints the unrolled playback of a tracker module: duration and loop point,
// voice channels, note and controller counts, the lowered note count and the
// effects the unroller does not model.
int runDumpTrackerIr(const std::string& path) {
    try {
        const midi2spc::tracker::TrackerModule module =
            midi2spc::tracker::loadTrackerModule(path);
        const midi2spc::tracker::UnrolledTracker unrolled =
            midi2spc::tracker::unrollTracker(module);
        const midi2spc::tracker::TrackerSamplePlan plan =
            midi2spc::tracker::buildTrackerSamplePlan(module, unrolled.usage);
        const midi2spc::SongIR lowered =
            midi2spc::ir::toSongIR(unrolled.song, plan);
        const midi2spc::ir::Song& song = unrolled.song;
        const midi2spc::tracker::UnrollStats& stats = unrolled.stats;

        // Seconds per tempo segment: one tracker tick lasts 2.5 / BPM seconds.
        double seconds = 0.0;
        std::int64_t previous = 0;
        double bpm = song.tempo.empty() ? 125.0 : song.tempo.front().bpm;
        for (const midi2spc::TempoEvent& change : song.tempo) {
            if (change.tick > previous) {
                seconds += static_cast<double>(change.tick - previous) *
                           2.5 / bpm;
                previous = change.tick;
            }
            bpm = change.bpm;
        }
        seconds += static_cast<double>(song.durationTicks - previous) *
                   2.5 / bpm;

        std::map<midi2spc::ir::EventKind, std::size_t> kinds;
        for (const midi2spc::ir::Event& event : song.events) {
            ++kinds[event.kind];
        }
        const auto count = [&](midi2spc::ir::EventKind kind) {
            const auto found = kinds.find(kind);
            return found == kinds.end() ? std::size_t{0} : found->second;
        };
        std::size_t tailChannels = 0;
        for (const midi2spc::ir::Channel& channel : song.channels) {
            tailChannels += channel.nnaTail ? 1 : 0;
        }
        std::size_t loweredNotes = 0;
        for (const midi2spc::Track& track : lowered.tracks) {
            loweredNotes += track.notes.size();
        }

        std::cout << "Format: " << module.formatName << ", "
                  << module.channelCount << " channels, speed "
                  << module.initialSpeed << ", start tempo "
                  << (song.tempo.empty() ? 125.0 : song.tempo.front().bpm)
                  << " BPM\n"
                  << "Rows played: " << stats.rowsPlayed << ", duration: "
                  << song.durationTicks << " ticks ("
                  << std::fixed << std::setprecision(3) << seconds
                  << " s)" << std::defaultfloat << '\n';
        if (stats.loopDetected) {
            std::cout << "Loop: repeats from tick " << song.loopStartTick
                      << '\n';
        } else if (stats.hitTickLimit) {
            std::cout << "Loop: none (stopped at the tick limit)\n";
        } else {
            std::cout << "Loop: none (ends at an end marker)\n";
        }
        std::cout << "Voice channels: " << song.channels.size() << " ("
                  << tailChannels << " carrying NNA tails)\n"
                  << "Note starts: " << stats.noteStarts << ", NNA tails: "
                  << stats.noteTails << ", lowered notes: " << loweredNotes
                  << '\n'
                  << "Events: " << song.events.size() << " (volume "
                  << count(midi2spc::ir::EventKind::Volume) << ", pan "
                  << count(midi2spc::ir::EventKind::Pan) << ", pitch "
                  << count(midi2spc::ir::EventKind::Pitch) << ", note ends "
                  << count(midi2spc::ir::EventKind::NoteOff) +
                         count(midi2spc::ir::EventKind::NoteCut) +
                         count(midi2spc::ir::EventKind::NoteFade)
                  << ")\n"
                  << "Tempo changes: " << song.tempo.size() << '\n'
                  << std::fixed << std::setprecision(2)
                  << "Largest pitch offset: "
                  << stats.maxPitchCents / 100.0 << " semitones"
                  << std::defaultfloat << '\n';
        if (stats.unsupportedEffects.empty()) {
            std::cout << "Unsupported effects: none\n";
        } else {
            std::cout << "Unsupported effects (rows):";
            for (const auto& [key, rows] : stats.unsupportedEffects) {
                std::cout << ' ' << unsupportedEffectLabel(key) << " x"
                          << rows;
            }
            std::cout << '\n';
        }
    } catch (const std::exception& error) {
        std::cerr << "Tracker error: " << error.what() << '\n';
        return 1;
    }
    return 0;
}


double kibibytes(std::size_t bytes) {
    return static_cast<double>(bytes) / 1024.0;
}

// The conversion report for a tracker song: voices, ARAM, samples and the
// approximations the conversion made. Printed on success and on overflow.
void printConversionReport(
    const midi2spc::TrackerCompileResult& converted,
    const std::string& inputPath
) {
    const midi2spc::TrackerConversionReport& report = converted.report;
    const midi2spc::AramBudget& budget = report.budget;
    const std::size_t used = budget.used();
    const std::size_t capacity = midi2spc::AramBudget::capacity;

    std::cout << "Conversion report: " << inputPath << '\n'
              << std::fixed << std::setprecision(1);
    std::cout << "Voices\n"
              << "  Pattern channels: " << report.patternChannels
              << ", virtual channel slots: " << report.virtualChannels;
    if (report.virtualChannels > report.patternChannels) {
        std::cout << " (" << report.virtualChannels - report.patternChannels
                  << " for NNA tails)";
    }
    std::cout << '\n'
              << "  Peak simultaneous notes: " << report.peakSimultaneousNotes
              << " of " << report.physicalVoices << " S-DSP voices\n"
              << "  Voice steals: " << report.voiceSteals
              << " (sounding notes cut: " << report.soundingNotesCut << ")\n"
              << "  Notes placed on a voice: " << report.notesAllocated << " of "
              << report.notesInput << " (dropped: " << report.notesDropped
              << ")\n"
              << "  Echo channels consolidated: "
              << report.echoChannelsConsolidated << '\n';

    std::cout << "ARAM (bytes)\n"
              << "  Driver code:      " << budget.driver_code << '\n'
              << "  Sequence:         " << budget.sequence_bytecode
              << " (raw " << report.rawSequenceBytes << ", "
              << report.sequenceSubroutines << " subroutines, "
              << (report.perVoiceSequence ? "per-voice, " : "")
              << (report.sequenceThinned ? "thinned" : "lossless") << ")\n"
              << "  Sample directory: " << budget.sample_directory << '\n'
              << "  BRR pool:         " << budget.brr_sample_pool
              << " (raw PCM " << report.rawPcmBytes << ", full-rate BRR "
              << report.brrBytesAtFullRate << ")\n"
              << "  Echo buffer:      " << budget.echo_buffer << '\n';
    if (used <= capacity) {
        std::cout << "  Total used:       " << used << " of " << capacity
                  << " (free " << capacity - used << ")\n";
    } else {
        std::cout << "  Total used:       " << used << " of " << capacity
                  << " (over by " << budget.overflow() << ")\n";
    }

    std::cout << "Samples\n"
              << "  Entries: " << report.sampleEntries << " ("
              << report.downsampledEntries << " below source rate)\n"
              << "  Lowest stored rate cap: " << report.sampleRateCap << " Hz"
              << (report.sampleRateReduced ? " (largest samples lowered to fit ARAM)" : "")
              << '\n'
              << "  Fit attempts: " << report.fitAttempts << '\n';
    if (report.headroomScaledEntries > 0) {
        std::cout << "  Scaled for BRR headroom: " << report.headroomScaledEntries
                  << " entr" << (report.headroomScaledEntries == 1 ? "y" : "ies")
                  << " (full-scale peaks)\n";
    }

    const midi2spc::SongIR& song = converted.song;
    std::cout << "Song\n"
              << "  Duration: " << song.duration_ticks << " ticks\n"
              << "  Loop: "
              << (song.loop_start_tick >= 0
                      ? "from tick " + std::to_string(song.loop_start_tick)
                      : std::string("none (ends at an end marker)"))
              << '\n';
    if (song.echo_hint.active) {
        std::cout << "  Echo: " << song.echo_hint.edl << " EDL steps, "
                  << song.echo_hint.links.size() << " channel(s):\n";
        for (const midi2spc::EchoLinkHint& link : song.echo_hint.links) {
            std::cout << "    channel " << link.echoChannel + 1 << " -> "
                      << link.sourceChannel + 1 << ", " << link.lagRows
                      << " rows, " << std::setprecision(0)
                      << link.matchFraction * 100.0 << "% of notes matched, level "
                      << link.levelRatio * 100.0 << "%" << std::setprecision(1)
                      << '\n';
        }
    }

    std::vector<std::string> warnings;
    if (report.sequenceThinned) {
        warnings.push_back(
            "Lossless sequence did not fit: controllers thinned within "
            "audible deadbands (volume 3/127, pan 4/127, pitch about 4 cents, "
            "widened in retry passes)");
    }
    if (report.sampleRateReduced) {
        warnings.push_back(
            "Sample rates lowered by size (largest first), lowest cap " +
            std::to_string(report.sampleRateCap) +
            " Hz: BRR " + std::to_string(report.brrBytesAtFullRate) +
            " -> " + std::to_string(report.brrBytes) + " bytes");
    }
    if (report.echoChannelsReverted > 0) {
        warnings.push_back(
            "Echo consolidation of " +
            std::to_string(report.echoChannelsReverted) +
            " channel(s) reverted: the echo build (S-DSP echo buffer) was "
            "larger than the plain build, or overflowed where it fits");
    }
    if (report.pitchCeilingEntries > 0) {
        warnings.push_back(
            std::to_string(report.pitchCeilingEntries) +
            " sample(s) pass the S-DSP pitch ceiling even at the lowest rate "
            "and play sharp");
    }
    if (report.maxPitchCents > 0.0) {
        warnings.push_back(
            "Largest pitch offset from the sounding key: " +
            std::to_string(report.maxPitchCents / 100.0) + " semitones");
    }
    if (report.hitTickLimit) {
        warnings.push_back("Unrolling stopped at the tick limit; the song is cut short");
    }
    if (report.noPlayableOrder) {
        warnings.push_back(
            "The order list has no playable pattern (only skip or end markers); "
            "the module plays nothing, as in libxmp");
    }
    for (const std::string& effect : report.unsupportedEffects) {
        warnings.push_back("Not modelled: " + effect);
    }
    for (const std::string& warning : converted.compilation.spc.warnings) {
        // The sequence line above already covers the thinning warning.
        if (warning.rfind("Lossless sequence did not fit", 0) == 0) {
            continue;
        }
        warnings.push_back(warning);
    }
    std::cout << "Warnings\n";
    if (warnings.empty()) {
        std::cout << "  none\n";
    }
    for (const std::string& warning : warnings) {
        std::cout << "  - " << warning << '\n';
    }
}

// Tracker songs use the tracker conversion: the fitted sample rate, the
// report, and no bundled SoundFont pack.
int runCompileTracker(
    const std::string& inputPath,
    const std::string& outputPath,
    const midi2spc::OptimizerConfig& config
) {
    const midi2spc::TrackerCompileResult converted =
        midi2spc::compileTrackerFile(inputPath, config);
    const midi2spc::CompilationResult& result = converted.compilation;
    printConversionReport(converted, inputPath);
    if (!result.canExportSpc) {
        std::cerr << "Not exportable to SPC: " << inputPath << '\n';
        for (const std::string& blocker : result.blockerReasons) {
            std::cerr << "  " << blocker << '\n';
        }
        return 1;
    }

    std::ofstream out(outputPath, std::ios::binary);
    if (!out) {
        std::cerr << "Cannot write " << outputPath << '\n';
        return 1;
    }
    out.write(
        reinterpret_cast<const char*>(result.spc.data.data()),
        static_cast<std::streamsize>(result.spc.data.size())
    );
    out.close();
    std::cout << "Wrote " << outputPath << '\n';
    return 0;
}

// Compiles one song (MIDI or tracker module) to an SPC file and reports the
// ARAM use, voice steals, echo and loop settings.
int runCompileToSpc(
    const std::string& inputPath,
    const std::string& outputPath,
    midi2spc::OptimizerConfig config
) {
    try {
        applyCliOverrides(config);
        if (midi2spc::isTrackerSongPath(inputPath)) {
            return runCompileTracker(inputPath, outputPath, config);
        }
        const midi2spc::SongIR song =
            midi2spc::loadSongAsSongIR(inputPath, config);
        const midi2spc::CompilationResult result =
            midi2spc::Compiler(bundledPackBank()).compile(song, config);
        if (!result.canExportSpc) {
            std::cerr << "Not exportable to SPC: " << inputPath << '\n';
            for (const std::string& blocker : result.blockerReasons) {
                std::cerr << "  " << blocker << '\n';
            }
            return 1;
        }

        std::ofstream out(outputPath, std::ios::binary);
        if (!out) {
            std::cerr << "Cannot write " << outputPath << '\n';
            return 1;
        }
        out.write(
            reinterpret_cast<const char*>(result.spc.data.data()),
            static_cast<std::streamsize>(result.spc.data.size())
        );
        out.close();

        const midi2spc::AramBudget& budget = result.spc.aramBudget;
        std::cout << "Compiled " << inputPath << " -> " << outputPath << '\n'
                  << "ARAM: " << budget.used() << " / "
                  << midi2spc::AramBudget::capacity << " bytes ("
                  << result.spc.sampleCount << " samples)\n"
                  << "Voice steals: " << result.voiceAllocation.totalVoiceSteals
                  << " (sounding notes cut: "
                  << result.voiceAllocation.soundingNoteCutCount
                  << "), notes allocated: "
                  << result.voiceAllocation.allocatedNoteCount << " of "
                  << result.voiceAllocation.inputNoteCount << '\n';
    } catch (const std::exception& error) {
        std::cerr << "Compile error: " << error.what() << '\n';
        return 1;
    }
    return 0;
}

void printUsage(const char* program) {
    std::cerr
        << "Usage: " << program
        << " [--stats] [--budget] [--exercise] [--audit-fidelity] "
           "[--preview-search] [--spc-report [--soundfont <sf2|sf3>]] "
           "[--drum-bake-report] [--bake-drums] "
           "[--render-wav <prefix> --soundfont <sf2|sf3>] "
           "[--no-hardware-noise] [--smart-trim <safe|balanced|aggressive>] "
           "[--tracker-min-rate <off|16000|8000|6000|4000>] "
           "[--auto-bundled-samples] [--procedural-fallback] "
           "[--all-voices] "
           "[--no-normalize] [--barebones] [--per-voice] "
           "[--first-layer-only] [--defer-encode] "
           "[--audit-pitch --soundfont <sf2|sf3>] "
           "[--drum-octave <midi key|all>:<octaves>] "
           "[--dump-tracker <mod|s3m|xm|it file>] "
           "[--dump-tracker-samples <mod|s3m|xm|it file>] "
           "[--dump-tracker-ir <mod|s3m|xm|it file>] "
           "[--render-preview-wav <out.wav> <song file>] "
           "[-o <output.spc> [--detect-echo-channels]] "
           "<midi-file|mod|s3m|xm|it file> [file ...]\n";
}



// Note label for a libxmp note code: MIDI key is the code minus one.
std::string trackerNoteLabel(std::uint8_t note) {
    switch (note) {
        case 0: return "---";
        case 0x81: return "OFF";
        case 0x82: return "CUT";
        case 0x83: return "FADE";
        default: break;
    }
    static constexpr std::array<const char*, 12> names = {
        "C-", "C#", "D-", "D#", "E-", "F-",
        "F#", "G-", "G#", "A-", "A#", "B-"
    };
    const int key = note - 1;
    return std::string(names[key % 12]) + std::to_string(key / 12 - 1);
}

std::string envelopeSummary(const midi2spc::ir::Envelope& envelope) {
    if (!envelope.enabled) {
        return "off";
    }
    std::ostringstream text;
    text << envelope.points.size() << " pts";
    if (envelope.sustain) {
        text << ", sustain " << envelope.sustainStart << "-"
             << envelope.sustainEnd;
    }
    if (envelope.loop) {
        text << ", loop " << envelope.loopStart << "-" << envelope.loopEnd;
    }
    if (envelope.sustainLoop) {
        text << ", sustain loop";
    }
    return text.str();
}

// Prints a summary of a tracker module as libxmp loaded it. Useful to check
// the loader against a file before the unroller uses it.
int runDumpTracker(const std::string& path) {
    try {
        const midi2spc::tracker::TrackerModule module =
            midi2spc::tracker::loadTrackerModule(path);
        const midi2spc::ir::Song& song = module.song;

        std::cout << "Title: \"" << song.title << "\"\n"
                  << "Format: " << module.formatName << '\n'
                  << "Channels: " << module.channelCount
                  << ", initial speed " << module.initialSpeed
                  << ", BPM " << song.tempo.front().bpm
                  << ", volume base " << module.volumeBase
                  << ", frequencies "
                  << (module.linearFrequencies ? "linear" : "Amiga")
                  << ", restart " << module.restartPosition << '\n';

        std::cout << "Orders (" << module.orders.size() << "):";
        for (const int order : module.orders) {
            std::cout << ' ';
            if (order >= static_cast<int>(module.patterns.size())) {
                std::cout << (order == 0xFE ? "skip" : order == 0xFF ? "end"
                                                                     : "?");
            } else {
                std::cout << order;
            }
        }
        std::cout << '\n';
        for (std::size_t index = 0; index < module.sequences.size(); ++index) {
            std::cout << "Sequence " << index << ": entry "
                      << module.sequences[index].entryPoint << ", duration "
                      << module.sequences[index].duration << '\n';
        }

        std::cout << "\nPatterns (" << module.patterns.size() << "):\n";
        for (std::size_t index = 0; index < module.patterns.size(); ++index) {
            const midi2spc::tracker::Pattern& pattern = module.patterns[index];
            std::size_t notes = 0;
            std::size_t effects = 0;
            for (const midi2spc::tracker::Cell& cell : pattern.cells) {
                notes += cell.note != 0;
                effects += cell.effect != 0 || cell.volumeEffect != 0;
            }
            std::cout << "  " << index << ": " << pattern.rows << " rows, "
                      << notes << " notes, " << effects << " effects\n";
        }
        if (!module.patterns.empty()) {
            const midi2spc::tracker::Pattern& first = module.patterns.front();
            const int channels = module.channelCount;
            const int shownRows = std::min(first.rows, 8);
            std::cout << "  Pattern 0, first " << shownRows << " rows:\n";
            for (int row = 0; row < shownRows; ++row) {
                std::cout << "    " << std::setw(2) << std::setfill('0')
                          << row << std::setfill(' ');
                for (int channel = 0; channel < channels; ++channel) {
                    const midi2spc::tracker::Cell& cell =
                        first.cells[static_cast<std::size_t>(row) *
                                        channels + channel];
                    std::cout << " | " << trackerNoteLabel(cell.note) << ' '
                              << std::hex << std::uppercase << std::setw(2)
                              << std::setfill('0')
                              << static_cast<int>(cell.instrument) << ' '
                              << std::setw(2)
                              << static_cast<int>(cell.volume) << ' '
                              << std::setw(2)
                              << static_cast<int>(cell.effect)
                              << std::setw(2)
                              << static_cast<int>(cell.effectParam)
                              << std::dec << std::setfill(' ');
                }
                std::cout << '\n';
            }
        }

        std::cout << "\nInstruments (" << song.instruments.size() << "):\n";
        for (std::size_t index = 0; index < song.instruments.size(); ++index) {
            const midi2spc::ir::Instrument& instrument = song.instruments[index];
            std::cout << "  " << index + 1 << " \"" << instrument.name
                      << "\": global volume " << instrument.globalVolume
                      << ", fadeout " << instrument.fadeout << '\n';
            std::cout << "     envelopes: volume "
                      << envelopeSummary(instrument.volumeEnvelope)
                      << "; panning " << envelopeSummary(instrument.panningEnvelope)
                      << "; pitch " << envelopeSummary(instrument.pitchEnvelope)
                      << '\n';
            for (std::size_t sub = 0; sub < instrument.subs.size(); ++sub) {
                const midi2spc::ir::SubInstrument& entry = instrument.subs[sub];
                std::cout << "     sub " << sub << ": sample "
                          << entry.sampleIndex << ", volume "
                          << entry.defaultVolume << ", transpose "
                          << entry.transpose << ", finetune "
                          << entry.finetune << ", NNA "
                          << static_cast<int>(entry.voice.newNoteAction)
                          << ", DCT "
                          << static_cast<int>(entry.voice.duplicateCheck)
                          << ", DCA "
                          << static_cast<int>(entry.voice.duplicateAction)
                          << '\n';
            }
        }

        std::cout << "\nSamples (" << song.samples.size() << "):\n";
        for (std::size_t index = 0; index < song.samples.size(); ++index) {
            const midi2spc::ir::Sample& sample = song.samples[index];
            const char* loop = "none";
            if (sample.loop == midi2spc::ir::LoopMode::Forward) {
                loop = "forward";
            } else if (sample.loop == midi2spc::ir::LoopMode::PingPong) {
                loop = "ping-pong";
            }
            std::cout << "  " << index + 1 << " \"" << sample.name << "\": "
                      << sample.pcm.size() << " frames, "
                      << std::fixed << std::setprecision(2) << sample.c5Speed
                      << " Hz, loop " << loop;
            if (sample.loop != midi2spc::ir::LoopMode::None) {
                std::cout << " " << sample.loopStart << "-"
                          << sample.loopEnd;
            }
            std::cout << (sample.isOneShot ? ", one-shot" : "") << '\n';
            std::cout << std::defaultfloat;
        }
    } catch (const std::exception& error) {
        std::cerr << "Tracker error: " << error.what() << '\n';
        return 1;
    }
    return 0;
}


struct ExerciseCase {
    std::string name;
    midi2spc::CompilationResult result;
    double milliseconds = 0.0;
};

ExerciseCase runExercise(
    const std::string& name,
    const midi2spc::SongIR& song,
    midi2spc::OptimizerConfig config
) {
    const auto start =
        std::chrono::steady_clock::now();
    ExerciseCase exercise;
    exercise.name = name;
    applyDrumOctaveSpecs(config, song);
    if (config.enableDrumBaking) {
        assignDrumSamplesForBaking(config, song);
    }
    exercise.result =
        midi2spc::Compiler(bundledPackBank()).compile(song, config);
    exercise.milliseconds =
        std::chrono::duration<double, std::milli>(
            std::chrono::steady_clock::now() - start
        ).count();
    return exercise;
}

void printDrumBakeReport(
    const std::string& path,
    const midi2spc::OptimizerConfig& config,
    const midi2spc::DrumBakeReport& report
) {
    std::cout << "=== DRUM BAKING REPORT ("
              << std::filesystem::path(path).filename().string()
              << ") ===\n"
              << std::fixed << std::setprecision(2)
              << "Sample Rate: " << config.drumBakeSampleRate
              << " Hz | Onset Window: " << config.drumBakeWindowTicks
              << " ticks | Ratio Step: " << config.drumBakeDbStep
              << " dB | Min Hits: " << config.drumBakeMinHits << '\n'
              << "Percussion Note Events: " << report.percussionNoteCount
              << " | Clustered Onsets: " << report.clusterCount << '\n'
              << "Baked Budget: " << report.budgetBytes
              << " bytes | Used: " << report.bakedBytes << " bytes ("
              << static_cast<double>(report.bakedBytes) / 1024.0
              << " KB)\n";
    std::cout << "--- Drum Pieces (bundled sample, length at "
              << config.drumBakeSampleRate << " Hz) ---\n";
    for (const midi2spc::DrumBakePiece& piece : report.pieces) {
        std::cout << "  " << std::left << std::setw(6) << piece.name
                  << std::right << std::setw(10) << std::setprecision(6)
                  << piece.seconds << " s " << std::setw(8)
                  << piece.frames << " frames " << std::setw(7)
                  << piece.soloBrrBytes << " B  "
                  << std::left << piece.samplePath << std::right << '\n';
    }
    std::cout << "Solo Kit BRR (" << report.pieces.size()
              << " pieces): " << report.soloKitBytes
              << " bytes at " << config.drumBakeSampleRate
              << " Hz; as stored in the pack: " << report.storedKitBytes
              << " bytes\n\n"
              << std::fixed << std::setprecision(2)
              << "--- Optimal Baked Samples to Generate ---\n"
              << std::left << std::setw(22) << "Combo"
              << std::setw(24) << "Gain Mix (Linear)" << std::right
              << std::setw(7) << "Hits" << std::setw(14)
              << "Voices Saved" << std::setw(11) << "BRR Bytes"
              << std::setw(10) << "PCM Smps" << '\n'
              << std::string(88, '-') << '\n';
    for (const midi2spc::BakedDrumCombo& combo : report.combos) {
        std::string names;
        std::string gains;
        for (std::size_t piece = 0; piece < combo.pitches.size(); ++piece) {
            names += (piece == 0 ? "" : " + ") +
                     midi2spc::drumBakeNoteName(combo.pitches[piece]);
            std::ostringstream gain;
            gain << std::fixed << std::setprecision(2)
                 << std::pow(10.0, combo.gainsDb[piece] / 40.0) << "x";
            gains += (piece == 0 ? "" : " : ") + gain.str();
        }
        std::cout << std::left << std::setw(22) << names
                  << std::setw(24) << gains << std::right
                  << std::setw(7) << combo.hitCount
                  << std::setw(14) << combo.voicesSaved
                  << std::setw(11) << combo.brrBytes
                  << std::setw(10) << combo.pcmFrames << '\n';
    }
    std::cout << "\n--- Onset Polyphony Before vs. After Baking ---\n";
    std::set<int> keys;
    for (const auto& [voices, count] : report.polyphonyBefore) {
        keys.insert(voices);
    }
    for (const auto& [voices, count] : report.polyphonyAfter) {
        keys.insert(voices);
    }
    for (const int voices : keys) {
        const auto before = report.polyphonyBefore.find(voices);
        const auto after = report.polyphonyAfter.find(voices);
        std::cout << "  " << voices << " simultaneous voice(s): "
                  << std::setw(5)
                  << (before == report.polyphonyBefore.end()
                          ? 0 : before->second)
                  << " -> " << std::setw(5)
                  << (after == report.polyphonyAfter.end()
                          ? 0 : after->second)
                  << '\n';
    }
    std::cout << "\nTotal S-DSP key-on triggers eliminated: "
              << report.triggersSaved << "\n\n";
}

int runDrumBakeReport(const std::vector<std::string>& paths) {
    for (const std::string& path : paths) {
        const midi2spc::SongIR song = midi2spc::parseMidiFile(path);
        midi2spc::OptimizerConfig config;
        config.enableDrumBaking = true;
        applyCliOverrides(config);
        assignDrumSamplesForBaking(config, song);
        const midi2spc::CompilationResult result =
            midi2spc::Compiler(bundledPackBank()).compile(song, config);
        printDrumBakeReport(path, config, result.drumBaking);
    }
    return 0;
}

void printExercise(const ExerciseCase& exercise) {
    const midi2spc::CompilationResult& result =
        exercise.result;
    std::cout
        << "  " << std::left << std::setw(24)
        << exercise.name
        << " notes=" << result.voiceAllocation.allocations.size()
        << " samples=" << result.spc.sampleCount
        << " brr=" << result.spc.aramBudget.brr_sample_pool
        << " seqraw=" << result.spc.rawSequenceBytes
        << " seq=" << result.spc.aramBudget.sequence_bytecode
        << " subs=" << result.spc.sequenceSubroutines
        << " aram=" << result.spc.aramBudget.used()
        << " cacheHits=" << result.spc.soundFontCacheHits
        << " valid=" << (result.canExportSpc ? "yes" : "no")
        << " ms=" << std::fixed << std::setprecision(2)
        << exercise.milliseconds
        << " phases="
        << result.chordMergeMilliseconds << '/'
        << result.echoOptimizationMilliseconds << '/'
        << result.channelPackingMilliseconds << '/'
        << result.voiceAllocationMilliseconds << '/'
        << result.spcCompilationMilliseconds
        << '\n';
}

std::map<int, std::size_t> pitchCounts(
    const midi2spc::SongIR& song
) {
    std::map<int, std::size_t> counts;
    for (const midi2spc::Track& track :
         song.tracks) {
        for (const midi2spc::Note& note :
             track.notes) {
            ++counts[note.pitch];
        }
    }
    return counts;
}

std::map<int, std::size_t> allocationPitchCounts(
    const midi2spc::CompilationResult& result
) {
    std::map<int, std::size_t> counts;
    for (const midi2spc::AllocatedVoice& voice :
         result.voiceAllocation.allocations) {
        ++counts[voice.pitch];
    }
    return counts;
}

double allocationTickMilliseconds(
    const midi2spc::SongIR& song,
    std::int64_t tick
) {
    double milliseconds = 0.0;
    std::int64_t currentTick = 0;
    double bpm = 120.0;
    for (const midi2spc::TempoEvent& tempo :
         song.tempo_events) {
        const std::int64_t end =
            std::min(tick, tempo.tick);
        if (end > currentTick) {
            milliseconds +=
                static_cast<double>(
                    end - currentTick
                ) * 60'000.0 /
                (bpm *
                 std::max(
                     1,
                     song.ticks_per_quarter_note
                 ));
            currentTick = end;
        }
        if (tempo.tick > tick) {
            break;
        }
        bpm =
            tempo.bpm > 0.0
                ? tempo.bpm
                : bpm;
    }
    if (tick > currentTick) {
        milliseconds +=
            static_cast<double>(
                tick - currentTick
            ) * 60'000.0 /
            (bpm *
             std::max(
                 1,
                 song.ticks_per_quarter_note
             ));
    }
    return milliseconds;
}

bool runRenderedAudioAudit(
    const midi2spc::CompilationResult& compilation,
    const midi2spc::OptimizerConfig& config
) {
    bool passed = true;
    const bool strictAudioWindows =
        compilation.originalPolyphony
            .max_simultaneous_notes <= 8;
    constexpr int outputSampleRate = 32'000;
    for (int channel = 0; channel < 8; ++channel) {
        std::vector<midi2spc::AllocatedVoice>
            channelAllocations;
        for (const midi2spc::AllocatedVoice& voice :
             compilation.voiceAllocation
                 .allocations) {
            if (voice.channel == channel) {
                channelAllocations.push_back(
                    voice
                );
            }
        }
        if (channelAllocations.empty()) {
            continue;
        }
        midi2spc::AllocatedScore channelScore;
        channelScore.song =
            compilation.optimizedSong;
        channelScore.allocations =
            channelAllocations;
        channelScore.recipes =
            compilation.mergedSamples;
        channelScore.echoParameters =
            compilation.echo.parameters;
        channelScore.aramBudget =
            compilation.echo.aramBudget;
        const midi2spc::SpcCompilationResult rendered =
            midi2spc::SpcCompiler(config).compile(
                channelScore
            );
        if (!rendered.validSpcImage) {
            std::cout
                << "    audio channel="
                << channel
                << " skipped=invalid-spc\n";
            passed = false;
            continue;
        }

        SNES_SPC* emulator = spc_new();
        if (emulator == nullptr ||
            spc_load_spc(
                emulator,
                rendered.data.data(),
                static_cast<long>(
                    rendered.data.size()
                )
            ) != nullptr) {
            if (emulator != nullptr) {
                spc_delete(emulator);
            }
            std::cout
                << "    audio channel="
                << channel
                << " skipped=load-failed\n";
            passed = false;
            continue;
        }
        spc_clear_echo(emulator);
        const double endSeconds =
            allocationTickMilliseconds(
                channelScore.song,
                channelScore.song.duration_ticks
            ) /
            1'000.0;
        const int sampleCount =
            static_cast<int>(
                std::ceil(
                    (endSeconds + 0.1) *
                    outputSampleRate
                )
            ) * 2;
        std::vector<short> pcm(
            static_cast<std::size_t>(
                sampleCount
            )
        );
        if (spc_play(
                emulator,
                sampleCount,
                pcm.data()
            ) != nullptr) {
            spc_delete(emulator);
            std::cout
                << "    audio channel="
                << channel
                << " skipped=play-failed\n";
            passed = false;
            continue;
        }
        std::vector<unsigned char> state(
            static_cast<std::size_t>(
                spc_file_size
            )
        );
        spc_save_spc(
            emulator,
            state.data()
        );
        // The sequence ends in the interpreter's END loop: a BRA -2 whose
        // address is the program counter once playback has finished.
        const int finalPc =
            state[0x25] |
            (static_cast<int>(
                state[0x26]
            ) << 8);
        const int finalRamPc =
            finalPc & 0xFFFF;
        const bool sequenceEnded =
            state[0x100 + finalRamPc] == 0x2F &&
            state[0x100 + finalRamPc + 1] == 0xFE;
        spc_delete(emulator);

        std::size_t silentNotes = 0;
        std::size_t zeroDurationNotes = 0;
        std::size_t hardwareShortNotes = 0;
        std::size_t printedSilentExamples = 0;
        std::size_t audibleNotes = 0;
        std::size_t globalNonZeroFrames = 0;
        std::size_t lastNonZeroFrame = 0;
        long double minimumEnergy =
            std::numeric_limits<
                long double>::max();
        long double maximumEnergy = 0.0;
        const std::size_t frameCount =
            pcm.size() / 2;
        for (std::size_t frame = 0;
             frame < frameCount;
             ++frame) {
            if (pcm[frame * 2] != 0 ||
                pcm[frame * 2 + 1] != 0) {
                ++globalNonZeroFrames;
                lastNonZeroFrame = frame;
            }
        }
        for (const midi2spc::AllocatedVoice& voice :
             channelAllocations) {
            if (voice.durationTicks <= 0) {
                ++zeroDurationNotes;
                continue;
            }
            const double startMilliseconds =
                allocationTickMilliseconds(
                    channelScore.song,
                    voice.startTick
                );
            const double endMilliseconds =
                allocationTickMilliseconds(
                    channelScore.song,
                    voice.startTick +
                        voice.durationTicks
                );
            const std::size_t startFrame =
                std::min(
                    frameCount,
                    static_cast<std::size_t>(
                        std::max(
                            0.0,
                            (startMilliseconds -
                             1.0) *
                            outputSampleRate /
                            1'000.0
                        )
                    )
                );
            const std::size_t endFrame =
                std::min(
                    frameCount,
                    static_cast<std::size_t>(
                        std::max(
                            static_cast<double>(
                                startFrame
                            ),
                            std::max(
                                static_cast<double>(
                                    startFrame + 1
                                ) * 1'000.0 /
                                    outputSampleRate,
                                std::min(
                                    endMilliseconds,
                                    startMilliseconds +
                                        (strictAudioWindows
                                             ? 60.0
                                             : 120.0)
                                )
                            ) *
                            outputSampleRate /
                            1'000.0
                        )
                    )
                );
            long double energy = 0.0;
            for (std::size_t frame =
                     startFrame;
                 frame < endFrame;
                 ++frame) {
                const long long left =
                    pcm[frame * 2];
                const long long right =
                    pcm[frame * 2 + 1];
                energy +=
                    left * left +
                    right * right;
            }
            if (endFrame > startFrame) {
                energy /=
                    static_cast<long double>(
                        endFrame - startFrame
                    );
            }
            minimumEnergy =
                std::min(
                    minimumEnergy,
                    energy
                );
            maximumEnergy =
                std::max(
                    maximumEnergy,
                    energy
                );
            if (energy > 1.0L) {
                ++audibleNotes;
            } else if (!strictAudioWindows &&
                       voice.durationTicks <=
                           8) {
                ++hardwareShortNotes;
            } else {
                ++silentNotes;
                if (printedSilentExamples < 12) {
                    const auto current =
                        std::find_if(
                            channelAllocations
                                .begin(),
                            channelAllocations.end(),
                            [&](const midi2spc::
                                    AllocatedVoice&
                                    candidate) {
                                return candidate
                                           .trackIndex ==
                                       voice.trackIndex &&
                                       candidate
                                           .originalNoteIndex ==
                                       voice
                                           .originalNoteIndex;
                            }
                        );
                    std::size_t nextAudibleFrame =
                        startFrame;
                    const std::size_t searchEnd =
                        std::min(
                            frameCount,
                            startFrame +
                                static_cast<
                                    std::size_t>(
                                    outputSampleRate /
                                    2
                                )
                        );
                    for (;
                         nextAudibleFrame <
                             searchEnd;
                         ++nextAudibleFrame) {
                        if (pcm[
                                nextAudibleFrame *
                                2
                            ] != 0 ||
                            pcm[
                                nextAudibleFrame *
                                    2 +
                                1
                            ] != 0) {
                            break;
                        }
                    }
                    std::cout
                        << "      silent note="
                        << voice.trackIndex
                        << '/'
                        << voice
                               .originalNoteIndex
                        << " pitch="
                        << voice.pitch
                        << " start="
                        << voice.startTick
                        << " duration="
                        << voice.durationTicks
                        << " velocity="
                        << voice.velocity
                        << " startMs="
                        << startMilliseconds
                        << " nextAudioOffsetMs="
                        << (nextAudibleFrame ==
                                    searchEnd
                                ? -1
                                : static_cast<
                                      long long>(
                                      (nextAudibleFrame -
                                       startFrame) *
                                      1'000 /
                                      outputSampleRate
                                  ))
                        << '\n';
                    if (current !=
                        channelAllocations.end()) {
                        if (current !=
                            channelAllocations
                                .begin()) {
                            const auto& before =
                                *std::prev(current);
                            std::cout
                                << "        before track="
                                << before.trackIndex
                                << '/'
                                << before
                                       .originalNoteIndex
                                << " pitch="
                                << before.pitch
                                << " end="
                                << (before.startTick +
                                    before.durationTicks)
                                << '\n';
                        }
                        const auto after =
                            std::next(current);
                        if (after !=
                            channelAllocations.end()) {
                            std::cout
                                << "        after track="
                                << after->trackIndex
                                << '/'
                                << after
                                       ->originalNoteIndex
                                << " pitch="
                                << after->pitch
                                << " start="
                                << after->startTick
                                << '\n';
                        }
                    }
                    ++printedSilentExamples;
                }
            }
        }
        std::cout
            << "    audio channel="
            << channel
            << " notes="
            << channelAllocations.size()
            << " audible="
            << audibleNotes
            << " silent="
            << silentNotes
            << " zeroDuration="
            << zeroDurationNotes
            << " hardwareShort="
            << hardwareShortNotes
            << " minRmsEnergy="
            << static_cast<long long>(
                minimumEnergy ==
                        std::numeric_limits<
                            long double>::max()
                    ? 0
                    : minimumEnergy
            )
            << " maxRmsEnergy="
            << static_cast<long long>(
                maximumEnergy
            )
            << " globalNonZeroFrames="
            << globalNonZeroFrames
            << " lastAudioMs="
            << (lastNonZeroFrame * 1'000 /
                outputSampleRate)
            << " expectedEndMs="
            << static_cast<long long>(
                endSeconds * 1'000.0
            )
            << " sequenceEnded="
            << (sequenceEnded ? "yes" : "no")
            << " finalPc=0x"
            << std::hex << finalPc
            << std::dec
            << '\n';
        if (silentNotes != 0 || !sequenceEnded) {
            passed = false;
        }
    }
    return passed;
}

void printTrackSummary(
    const midi2spc::SongIR& song,
    std::int64_t endTick
) {
    for (const midi2spc::Track& track :
         song.tracks) {
        std::size_t inRange = 0;
        std::set<int> channels;
        for (const midi2spc::Note& note :
             track.notes) {
            if (note.start_tick < endTick) {
                ++inRange;
                channels.insert(note.channel);
            }
        }
        std::cout
            << "    track=" << track.index
            << " name=\"" << track.name
            << "\" totalNotes="
            << track.notes.size()
            << " rangeNotes=" << inRange
            << " midiChannels=";
        if (channels.empty()) {
            std::cout << '-';
        } else {
            bool first = true;
            for (const int channel : channels) {
                if (!first) {
                    std::cout << ',';
                }
                std::cout << channel + 1;
                first = false;
            }
        }
        midi2spc::SongIR trackOnly = song;
        trackOnly.tracks = {track};
        trackOnly.duration_ticks = endTick;
        std::erase_if(
            trackOnly.tracks.front().notes,
            [endTick](const midi2spc::Note& note) {
                return note.start_tick >= endTick;
            }
        );
        std::cout
            << " peak32="
            << midi2spc::calculatePolyphony(
                   trackOnly
               ).max_simultaneous_notes;
        std::cout << '\n';
    }
}

int runFidelityAudit(
    const std::vector<std::string>& paths
) {
    bool allPassed = true;
    for (const std::string& path : paths) {
        const midi2spc::SongIR song =
            midi2spc::parseMidiFile(path);
        const int barsToInspect = 32;
        const std::int64_t barTicks =
            static_cast<std::int64_t>(
                song.ticks_per_quarter_note
            ) * 4;
        const std::int64_t auditEnd =
            std::min(
                song.duration_ticks,
                barTicks * barsToInspect
            );
        std::cout
            << "Fidelity audit: " << path
            << "\n  TPQ=" << song.ticks_per_quarter_note
            << " first32Ticks=" << auditEnd
            << " sourcePeak="
            << midi2spc::calculatePolyphony(song)
                   .max_simultaneous_notes
            << '\n';
        printTrackSummary(song, auditEnd);
        std::size_t rangeSustainSpans = 0;
        for (const midi2spc::SustainSpan& span :
             song.sustain_spans) {
            if (span.start_tick < auditEnd) {
                ++rangeSustainSpans;
            }
        }
        std::cout
            << "  sustainSpansInRange="
            << rangeSustainSpans << '\n';

        midi2spc::SongIR firstSection =
            midi2spc::SongSplitter::slice(
                song,
                {
                    0,
                    auditEnd
                }
            );
        midi2spc::OptimizerConfig lossless;
        lossless.removeEmptyTracks = false;
        lossless.enableSampleMerging = false;
        lossless.extractHardwareEcho = false;
        lossless.enableHocketChannelPacking = false;
        lossless.enableSmartVoiceStealing = true;
        lossless.enableDynamicVoiceAllocation =
            true;
        lossless.enableSequenceCompression = true;
        lossless.thinContinuousControllers = false;
        lossless.useUniversalPlaceholderBrr =
            true;
        lossless.enabledTracks.assign(
            song.tracks.size(),
            true
        );

        const midi2spc::CompilationResult losslessResult =
            midi2spc::Compiler().compile(
                firstSection,
                lossless
            );
        const std::map<int, std::size_t> sourcePitches =
            pitchCounts(firstSection);
        const std::map<int, std::size_t> allocatedPitches =
            allocationPitchCounts(losslessResult);
        const bool exactPitches =
            sourcePitches == allocatedPitches;
        std::size_t sourceNotes = 0;
        for (const auto& [pitch, count] :
             sourcePitches) {
            (void)pitch;
            sourceNotes += count;
        }
        std::map<int, std::set<int>> channelsByTrack;
        for (const midi2spc::AllocatedVoice& voice :
             losslessResult.voiceAllocation
                 .allocations) {
            channelsByTrack[voice.trackIndex]
                .insert(voice.channel);
        }
        std::cout
            << "  lossless32 sourceNotes="
            << sourceNotes
            << " allocationNotes="
            << losslessResult.voiceAllocation
                   .allocations.size()
            << " emittedNoteOns="
            << losslessResult.spc.emittedNoteOnCount
            << " exactPitches="
            << (exactPitches ? "yes" : "no")
            << " peak="
            << losslessResult.originalPolyphony
                   .max_simultaneous_notes
            << " truncations="
            << losslessResult.voiceAllocation
                   .truncatedNoteCount
            << " drops="
            << losslessResult.voiceAllocation
                   .droppedNoteCount
            << " subroutines="
            << losslessResult.spc
                   .sequenceSubroutines
            << " loops="
            << losslessResult.spc
                   .sequenceLoops
            << " valid="
            << (losslessResult.spc.validSpcImage
                    ? "yes"
                    : "no")
            << '\n';
        for (const auto& [track, channels] :
             channelsByTrack) {
            std::cout
                << "    sourceTrack=" << track
                << " sdspChannels=";
            bool first = true;
            for (const int channel : channels) {
                if (!first) {
                    std::cout << ',';
                }
                std::cout << channel;
                first = false;
            }
            std::cout << '\n';
        }

        if (!exactPitches ||
            losslessResult.spc.emittedPitchCounts !=
                sourcePitches ||
            losslessResult.voiceAllocation
                    .allocatedNoteCount !=
                sourceNotes ||
            losslessResult.voiceAllocation
                    .droppedNoteCount != 0) {
            std::cerr
                << "  FAIL: lossless 32-bar path changed "
                   "note count or pitch multiset\n";
            allPassed = false;
        }
        if (!runRenderedAudioAudit(
                losslessResult,
                lossless
            )) {
            std::cerr
                << "  FAIL: rendered SPC audio "
                   "contains silent expected notes\n";
            allPassed = false;
        }

        struct AuditCase {
            const char* name;
            bool chord;
            bool echo;
            bool packing;
            bool stealing;
            bool compression;
            bool placeholder;
            bool reduction;
        };
        const std::array<AuditCase, 9> cases{{
            {"dynamic", false, false, false, true, false, true, false},
            {"no-stealing", false, false, false, false, false, true, false},
            {"chords", true, false, false, true, false, true, false},
            {"echo", false, true, false, true, false, true, false},
            {"hocket", false, false, true, true, false, true, false},
            {"stealing", false, false, false, true, false, true, false},
            {"compression", false, false, false, true, true, true, false},
            {"placeholder", false, false, false, true, false, true, false},
            {"reduce64", false, false, false, true, false, true, true}
        }};
        for (const AuditCase& audit : cases) {
            midi2spc::OptimizerConfig config =
                lossless;
            config.enableSampleMerging =
                audit.chord;
            config.extractHardwareEcho =
                audit.echo;
            config.enableHocketChannelPacking =
                audit.packing;
            config.enableSmartVoiceStealing =
                audit.stealing;
            config.enableSequenceCompression =
                audit.compression;
            config.useUniversalPlaceholderBrr =
                audit.placeholder;
            config.enableSampleCountReduction =
                audit.reduction;
            config.maxAllowedSamples = 64;
            const midi2spc::CompilationResult result =
                midi2spc::Compiler().compile(
                    firstSection,
                    config
                );
            const bool unexpectedNoteLoss =
                !audit.chord &&
                !audit.echo &&
                audit.stealing &&
                result.voiceAllocation
                        .droppedNoteCount != 0;
            std::cout
                << "  case=" << std::left
                << std::setw(12) << audit.name
                << " allocated="
                << result.voiceAllocation
                       .allocations.size()
                << " emitted="
                << result.spc.emittedNoteOnCount
                << " trunc="
                << result.voiceAllocation
                       .truncatedNoteCount
                << " drops="
                << result.voiceAllocation
                       .droppedNoteCount
                << " channels="
                << result.compactedPolyphony
                       .max_simultaneous_notes
                << " seq="
                << result.spc.rawSequenceBytes
                << "->"
                << result.spc.sequenceBytes
                << " valid="
                << (result.spc.validSpcImage
                        ? "yes"
                        : "no")
                << '\n';
            if (unexpectedNoteLoss ||
                result.spc.emittedNoteOnCount !=
                    result.voiceAllocation
                        .allocations.size() ||
                result.compactedPolyphony
                        .max_simultaneous_notes >
                    8) {
                allPassed = false;
            }
        }
        std::cout
            << "  result="
            << (allPassed ? "PASS" : "FAIL")
            << '\n';
    }
    return allPassed ? 0 : 1;
}

int runPreviewSearch(
    const std::vector<std::string>& paths
) {
    midi2spc::SampleBank sampleBank;
    sampleBank.loadAddmusicKPack(
        std::filesystem::current_path() /
        "gui/Resources/BRR_samples_pack"
    );
    const std::array<int, 10> partCounts{{
        2, 4, 8, 12, 16, 24, 32, 40, 48, 64
    }};
    for (const std::string& path : paths) {
        const midi2spc::SongIR song =
            midi2spc::parseMidiFile(path);
        const midi2spc::PolyphonyStats sourceStats =
            midi2spc::calculatePolyphony(song);
        std::size_t sourceNotes = 0;
        for (const midi2spc::Track& track :
             song.tracks) {
            sourceNotes += track.notes.size();
        }
        std::cout
            << "Preview search: " << path
            << " sourceNotes=" << sourceNotes
            << " peak=" << sourceStats
                                .max_simultaneous_notes
            << '\n';

        struct SearchVariant {
            const char* name;
            bool placeholder;
            bool autoSamples;
            bool muteDrums;
            bool chords;
            bool echo;
            bool hocket;
            bool compression;
        };
        const std::array<SearchVariant, 8>
            variants{{
                {"fallback", true, false, false, false, false, false, true},
                {"placeholder-no-drums", true, false, true, false, false, false, true},
                {"samples-no-drums", false, true, true, false, false, false, true},
                {"samples-hocket", false, true, true, false, false, true, true},
                {"samples-chords", false, true, true, true, false, false, true},
                {"samples-echo", false, true, true, false, true, false, true},
                {"samples-complete", false, true, false, true, true, true, true},
                {"placeholder-complete", true, false, false, false, false, false, true}
            }};

        for (const SearchVariant& variant :
             variants) {
            midi2spc::OptimizerConfig config;
            config.useUniversalPlaceholderBrr =
                variant.placeholder;
            config.autoAssignBundledSamples =
                variant.autoSamples;
            config.enableDynamicSampleOctaves =
                variant.autoSamples;
            config.enableSampleMerging =
                variant.chords;
            config.extractHardwareEcho =
                variant.echo;
            config.enableHocketChannelPacking =
                variant.hocket;
            config.enableSequenceCompression =
                variant.compression;
            config.enableDynamicVoiceAllocation =
                true;
            config.enableSmartVoiceStealing =
                true;
            config.enableSampleCountReduction =
                true;
            config.maxAllowedSamples = 64;
            config.enabledTracks.assign(
                song.tracks.size(),
                true
            );
            if (variant.muteDrums) {
                for (const midi2spc::Track& track :
                     song.tracks) {
                    if (track.isDrumTrack) {
                        config.enabledTracks[
                            static_cast<std::size_t>(
                                track.index
                            )
                        ] = false;
                    }
                }
            }

            bool foundPlayableSplit = false;
            for (const int partCount :
                 partCounts) {
                config.splitPartCount = partCount;
                config.splitMode =
                    midi2spc::SplitMode::
                        EqualParts;
                const std::vector<
                    midi2spc::SongSplitRange
                > ranges =
                    midi2spc::SongSplitter::ranges(
                        song,
                        config
                    );
                std::size_t validParts = 0;
                std::size_t totalAllocations = 0;
                std::size_t totalTruncations = 0;
                std::size_t maxAram = 0;
                std::size_t totalAudioFrames = 0;
                std::size_t activeAudioFrames = 0;
                std::size_t clippedAudioSamples = 0;
                std::size_t totalAudioSamples = 0;
                for (const midi2spc::
                         SongSplitRange& range :
                     ranges) {
                    const midi2spc::CompilationResult
                        part =
                            midi2spc::Compiler(
                                sampleBank
                            ).compile(
                                midi2spc::
                                    SongSplitter::
                                        slice(
                                            song,
                                            range
                                        ),
                                config
                            );
                    totalAllocations +=
                        part.voiceAllocation
                            .allocations.size();
                    totalTruncations +=
                        part.voiceAllocation
                            .truncatedNoteCount;
                    maxAram = std::max(
                        maxAram,
                        part.spc.aramBudget.used()
                    );
                    if (!part.spc.validSpcImage) {
                        continue;
                    }
                    ++validParts;
                    SNES_SPC* emulator = spc_new();
                    if (emulator == nullptr ||
                        spc_load_spc(
                            emulator,
                            part.spc.data.data(),
                            static_cast<long>(
                                part.spc.data.size()
                            )
                        ) != nullptr) {
                        if (emulator != nullptr) {
                            spc_delete(emulator);
                        }
                        continue;
                    }
                    const int frames =
                        static_cast<int>(
                            std::ceil(
                                std::max(
                                    0.02,
                                    range.endSeconds -
                                        range.startSeconds
                                ) *
                                spc_sample_rate
                            )
                        );
                    std::vector<short> pcm(
                        static_cast<std::size_t>(
                            frames * 2
                        )
                    );
                    if (spc_play(
                            emulator,
                            static_cast<int>(
                                pcm.size()
                            ),
                            pcm.data()
                        ) == nullptr) {
                        totalAudioSamples +=
                            pcm.size();
                        for (const short sample :
                             pcm) {
                            if (std::abs(
                                    static_cast<int>(
                                        sample
                                    )
                                ) >= 32'760) {
                                ++clippedAudioSamples;
                            }
                        }
                        for (int frame = 0;
                             frame < frames;
                             ++frame) {
                            ++totalAudioFrames;
                            if (pcm[
                                    frame * 2
                                ] != 0 ||
                                pcm[
                                    frame * 2 +
                                    1
                                ] != 0) {
                                ++activeAudioFrames;
                            }
                        }
                    }
                    spc_delete(emulator);
                }
                const double activeRatio =
                    totalAudioFrames > 0
                        ? static_cast<double>(
                              activeAudioFrames
                          ) /
                          static_cast<double>(
                              totalAudioFrames
                          )
                        : 0.0;
                std::cout
                    << "  " << std::left
                    << std::setw(24)
                    << variant.name
                    << " parts=" << partCount
                    << " valid="
                    << validParts << '/'
                    << ranges.size()
                    << " allocations="
                    << totalAllocations
                    << " trunc="
                    << totalTruncations
                    << " maxAram="
                    << maxAram
                    << " active="
                    << std::fixed
                    << std::setprecision(3)
                    << activeRatio
                    << " clipped="
                    << std::fixed
                    << std::setprecision(5)
                    << (totalAudioSamples > 0
                            ? static_cast<double>(
                                  clippedAudioSamples
                              ) /
                              static_cast<double>(
                                  totalAudioSamples
                              )
                            : 0.0)
                    << '\n';
                if (validParts ==
                    ranges.size()) {
                    foundPlayableSplit = true;
                    break;
                }
            }
            if (!foundPlayableSplit) {
                std::cerr
                    << "  no fully valid split found "
                       "for "
                    << variant.name << '\n';
            }
        }
    }
    return 0;
}

int runFunctionalExercise(
    const std::vector<std::string>& paths
) {
    bool allPassed = true;
    for (const std::string& path : paths) {
        std::cout << "Exercise: " << path << '\n';
        const midi2spc::SongIR song =
            midi2spc::parseMidiFile(path);

        std::size_t originalNotes = 0;
        for (const midi2spc::Track& track : song.tracks) {
            originalNotes += track.notes.size();
        }
        std::cout
            << "  parsed tracks=" << song.tracks.size()
            << " notes=" << originalNotes
            << " tpq=" << song.ticks_per_quarter_note
            << '\n';
        std::size_t detectedDrumTracks = 0;
        for (const midi2spc::Track& track : song.tracks) {
            if (track.isDrumTrack) {
                ++detectedDrumTracks;
            }
        }
        std::cout
            << "  drum tracks=" << detectedDrumTracks
            << " percussion pieces="
            << midi2spc::DrumDetector::analyze(song).size()
            << '\n';

        midi2spc::OptimizerConfig baseline;
        baseline.enableSampleMerging = true;
        baseline.extractHardwareEcho = true;
        baseline.enableParallelConversion = false;
        const ExerciseCase sequential =
            runExercise("Baseline sequential", song, baseline);
        printExercise(sequential);

        baseline.enableParallelConversion = true;
        const ExerciseCase parallel =
            runExercise("Baseline parallel", song, baseline);
        printExercise(parallel);

        midi2spc::OptimizerConfig placeholder =
            baseline;
        placeholder.useUniversalPlaceholderBrr = true;
        const ExerciseCase placeholderCase =
            runExercise(
                "Universal BRR",
                song,
                placeholder
            );
        printExercise(placeholderCase);

        midi2spc::OptimizerConfig reduction =
            baseline;
        reduction.enableSampleCountReduction = true;
        reduction.maxAllowedSamples = 64;
        reduction.shareSamplesAcrossSimilarGmPrograms = true;
        reduction.disableChordBakingWhenSampleLimited = true;
        const ExerciseCase reductionCase =
            runExercise(
                "Sample reduction 64",
                song,
                reduction
            );
        printExercise(reductionCase);

        midi2spc::OptimizerConfig drumEssential =
            placeholder;
        for (const midi2spc::DrumKitPieceUsage& piece :
             midi2spc::DrumDetector::analyze(song)) {
            const bool essential =
                piece.category ==
                    midi2spc::DrumCategory::Kick ||
                piece.category ==
                    midi2spc::DrumCategory::Snare ||
                piece.category ==
                    midi2spc::DrumCategory::HiHat;
            if (!essential) {
                drumEssential.mutedDrumNotes.insert(
                    static_cast<std::uint8_t>(
                        piece.noteNumber
                    )
                );
            }
        }
        const ExerciseCase essentialCase =
            runExercise(
                "Essential drums",
                song,
                drumEssential
            );
        printExercise(essentialCase);

        midi2spc::OptimizerConfig muted =
            placeholder;
        muted.enabledTracks.assign(song.tracks.size(), true);
        std::size_t mutedTrack = 0;
        std::size_t mutedTrackNotes = 0;
        for (std::size_t index = 0;
             index < song.tracks.size();
             ++index) {
            if (song.tracks[index].notes.size() >
                mutedTrackNotes) {
                mutedTrackNotes =
                    song.tracks[index].notes.size();
                mutedTrack = index;
            }
        }
        if (!muted.enabledTracks.empty()) {
            muted.enabledTracks[mutedTrack] = false;
        }
        const ExerciseCase muteCase =
            runExercise(
                "Largest track muted",
                song,
                muted
            );
        printExercise(muteCase);

        midi2spc::OptimizerConfig previewSafe =
            placeholder;
        previewSafe.maxAllowedSamples = 32;
        previewSafe.enableSampleCountReduction = true;
        const ExerciseCase previewCase =
            runExercise(
                "Placeholder preview",
                song,
                previewSafe
            );
        printExercise(previewCase);

        if (placeholderCase.result.spc.sampleCount != 1 ||
            placeholderCase.result.spc.aramBudget.brr_sample_pool >
                18) {
            std::cerr
                << "  FAIL: universal placeholder did not collapse "
                   "the sample pool to one <=18-byte BRR sample\n";
            allPassed = false;
        }
        if (placeholderCase.result.spc.aramBudget.brr_sample_pool >=
            parallel.result.spc.aramBudget.brr_sample_pool &&
            parallel.result.spc.sampleCount > 1) {
            std::cerr
                << "  FAIL: universal placeholder did not reduce "
                   "the BRR pool\n";
            allPassed = false;
        }
        if (reductionCase.result.spc.sampleCount >
            reduction.maxAllowedSamples) {
            std::cerr
                << "  FAIL: sample reduction exceeded "
                << reduction.maxAllowedSamples << '\n';
            allPassed = false;
        }
        if (muteCase.result.voiceAllocation.allocations.size() >
            previewCase.result.voiceAllocation.allocations.size()) {
            std::cerr
                << "  FAIL: track muting did not affect allocation\n";
            allPassed = false;
        }
        if (previewCase.result.spc.aramBudget.used() >
                midi2spc::AramBudget::capacity &&
            !previewCase.result.exceedsAramBudget) {
            std::cerr
                << "  FAIL: over-ARAM preview was not reported\n";
            allPassed = false;
        }
        if (previewCase.result.canExportSpc !=
                previewCase.result.spc.validSpcImage ||
            (previewCase.result.canExportSpc &&
             previewCase.result.spc.data.size() != 66'048)) {
            std::cerr
                << "  FAIL: SPC validity/export status mismatch\n";
            allPassed = false;
        }
        if (previewCase.result.spc.validSpcImage) {
            SNES_SPC* emulator = spc_new();
            bool previewValid =
                emulator != nullptr &&
                spc_load_spc(
                    emulator,
                    previewCase.result.spc.data.data(),
                    static_cast<long>(
                        previewCase.result.spc.data.size()
                    )
                ) == nullptr;
            std::array<short, 1'024> previewSamples{};
            if (previewValid) {
                previewValid =
                    spc_play(
                        emulator,
                        static_cast<int>(previewSamples.size()),
                        previewSamples.data()
                    ) == nullptr;
            }
            if (emulator != nullptr) {
                spc_delete(emulator);
            }
            if (!previewValid) {
                std::cerr
                    << "  FAIL: SPC preview emulator rejected output\n";
                allPassed = false;
            }
        }
        if (parallel.result.compactedPolyphony
                .max_simultaneous_notes > 8) {
            std::cerr
                << "  FAIL: compacted polyphony exceeded eight\n";
            allPassed = false;
        }
        for (const midi2spc::AllocatedVoice& voice :
             parallel.result.voiceAllocation.allocations) {
            if (voice.channel < 0 || voice.channel > 7) {
                std::cerr
                    << "  FAIL: invalid S-DSP channel assignment\n";
                allPassed = false;
                break;
            }
        }

        std::cout
            << "  blockers="
            << previewCase.result.blockerReasons.size()
            << " warnings="
            << previewCase.result.validationWarnings.size()
            << " result="
            << (allPassed ? "PASS" : "FAIL")
            << '\n';
    }
    return allPassed ? 0 : 1;
}

} // namespace

int runSpcReport(
    const std::vector<std::string>& paths,
    const std::string& soundFontPath
) {
    for (const std::string& path : paths) {
        const midi2spc::SongIR song =
            midi2spc::parseMidiFile(path);
        midi2spc::OptimizerConfig config;
        if (!soundFontPath.empty()) {
            config.soundFontPath = soundFontPath;
            config.useSoundFontForSpc = true;
        }
        applyCliOverrides(config);
        const ExerciseCase report =
            runExercise(
                soundFontPath.empty()
                    ? std::string("Default")
                    : std::string("SoundFont"),
                song,
                config
            );
        std::cout << "SPC report: " << path << '\n';
        printExercise(report);
        const midi2spc::VoiceAllocationResult& voices =
            report.result.voiceAllocation;
        std::cout << "  voices: input=" << voices.inputNoteCount
                  << " allocated=" << voices.allocations.size()
                  << " steals=" << voices.totalVoiceSteals
                  << " truncated=" << voices.truncatedNoteCount
                  << " dropped=" << voices.droppedNoteCount
                  << " soundingCuts=" << voices.soundingNoteCutCount
                  << " emittedNoteOns="
                  << report.result.spc.emittedNoteOnCount << '\n';
        for (const midi2spc::SpcSampleSummary& sample :
             report.result.spc.sampleSummaries) {
            std::cout
                << "    sample " << std::setw(2) << sample.index
                << " rate=" << std::setw(5) << sample.sampleRate
                << " root=" << std::setw(3) << sample.basePitch
                << " frames=" << std::setw(6) << sample.pcmFrames
                << " loop=" << (sample.looped ? "yes" : "no ")
                << " brr=" << std::setw(6) << sample.brrBytes
                << (sample.soundFontNative ? " native-sf2" : "")
                << '\n';
        }
        for (const midi2spc::SoundFontRowInfo& row :
             report.result.spc.soundFontRows) {
            std::cout << "    row "
                      << (row.plan.drum
                              ? "drum " + std::to_string(row.plan.midiNote)
                              : "track " +
                                    std::to_string(row.plan.trackIndex))
                      << " samples=" << row.plan.sampleGroups.size()
                      << " bytes=" << row.sampleBytes
                      << " cached=" << (row.cached ? "yes" : "no")
                      << " rate=" << row.sampleRate
                      << " root=" << row.rootNote
                      << " loop=" << row.loopStart << ".." << row.loopEnd
                      << " wave=" << row.waveform.size()
                      << " preset=\"" << row.presetName << "\"\n";
        }
        for (const std::string& warning :
             report.result.spc.warnings) {
            std::cout << "  warning: " << warning << '\n';
        }
        for (const std::string& blocker :
             report.result.spc.blockers) {
            std::cout << "  blocker: " << blocker << '\n';
        }
    }
    return 0;
}

// Per SoundFont sample: how far the S-DSP's playback of each voice is from the
// ratio the SF2 zone asks for. One line per sample, then the overall figures.
int runPitchAudit(
    const std::vector<std::string>& paths,
    const std::string& soundFontPath
) {
    if (soundFontPath.empty()) {
        std::cerr << "--audit-pitch needs --soundfont\n";
        return 2;
    }
    for (const std::string& path : paths) {
        const midi2spc::SongIR song =
            midi2spc::parseMidiFile(path);
        midi2spc::OptimizerConfig config;
        config.soundFontPath = soundFontPath;
        config.useSoundFontForSpc = true;
        applyCliOverrides(config);
        const ExerciseCase report =
            runExercise("SoundFont", song, config);
        std::cout << "Pitch audit: " << path << '\n';
        std::size_t bendEvents = 0;
        for (const midi2spc::ControllerEvent& event :
             report.result.sourceSong.controller_events) {
            bendEvents += event.pitchBend ? 1 : 0;
        }
        std::cout << "  pitch-bend events in song: " << bendEvents << '\n';
        if (report.result.spc.sampleSummaries.empty()) {
            for (const std::string& blocker :
                 report.result.spc.blockers) {
                std::cout << "  blocker: " << blocker << '\n';
            }
            continue;
        }
        std::size_t voices = 0;
        double centsSum = 0.0;
        double centsMax = 0.0;
        for (const midi2spc::SpcSampleSummary& sample :
             report.result.spc.sampleSummaries) {
            if (sample.soundFontVoices == 0) {
                continue;
            }
            voices += sample.soundFontVoices;
            centsSum += sample.meanAbsCentsError *
                        static_cast<double>(sample.soundFontVoices);
            centsMax = std::max(centsMax, sample.maxAbsCentsError);
            std::cout
                << "  sample " << std::setw(2) << sample.index
                << " rate=" << std::setw(5) << sample.sampleRate
                << " root=" << std::setw(3) << sample.basePitch
                << " tune=" << std::setw(4) << sample.fineTuning256
                << " melodic=" << std::setw(4)
                << sample.soundFontVoices - sample.soundFontDrumVoices
                << " drum=" << std::setw(4)
                << sample.soundFontDrumVoices
                << std::fixed << std::setprecision(2)
                << " meanAbsCents=" << std::setw(7)
                << sample.meanAbsCentsError
                << " maxAbsCents=" << std::setw(8)
                << sample.maxAbsCentsError
                << std::defaultfloat << '\n';
        }
        std::cout << std::fixed << std::setprecision(2)
                  << "  summary: voices=" << voices
                  << " meanAbsCents="
                  << (voices > 0 ? centsSum / static_cast<double>(voices)
                                 : 0.0)
                  << " maxAbsCents=" << centsMax << std::defaultfloat
                  << '\n';
    }
    return 0;
}

void writeStereoWav(
    const std::string& path,
    const std::vector<short>& interleaved,
    int sampleRate
) {
    std::ofstream out(path, std::ios::binary);
    const auto dataBytes =
        static_cast<std::uint32_t>(interleaved.size() * 2);
    const auto put16 = [&out](std::uint16_t value) {
        const char bytes[2] = {
            static_cast<char>(value & 0xFF),
            static_cast<char>(value >> 8),
        };
        out.write(bytes, 2);
    };
    const auto put32 = [&put16](std::uint32_t value) {
        put16(static_cast<std::uint16_t>(value & 0xFFFF));
        put16(static_cast<std::uint16_t>(value >> 16));
    };
    out.write("RIFF", 4);
    put32(36 + dataBytes);
    out.write("WAVEfmt ", 8);
    put32(16);
    put16(1);
    put16(2);
    put32(static_cast<std::uint32_t>(sampleRate));
    put32(static_cast<std::uint32_t>(sampleRate) * 4);
    put16(4);
    put16(16);
    out.write("data", 4);
    put32(dataBytes);
    out.write(
        reinterpret_cast<const char*>(interleaved.data()),
        dataBytes
    );
}

// Renders the SoundFont reference preview and the emulated exported SPC of
// the same song, both at 32 kHz stereo, so the two can be compared.
int runRenderWav(
    const std::string& midiPath,
    const std::string& soundFontPath,
    const std::string& prefix
) {
    constexpr int sampleRate = 32'000;
    const midi2spc::SongIR song =
        midi2spc::parseMidiFile(midiPath);
    midi2spc::OptimizerConfig config;
    config.soundFontPath = soundFontPath;
    config.useSoundFontForSpc = !soundFontPath.empty();
    applyCliOverrides(config);
    const midi2spc::CompilationResult result =
        midi2spc::Compiler().compile(song, config);
    if (!result.canExportSpc) {
        std::cerr << "Song is not exportable to SPC; "
                     "no SPC audio to render\n";
        return 1;
    }

    const double seconds =
        allocationTickMilliseconds(
            song,
            song.duration_ticks
        ) /
            1'000.0 +
        0.5;
    const auto sampleCount = static_cast<std::size_t>(
        std::ceil(seconds * sampleRate) * 2
    );

    SNES_SPC* emulator = spc_new();
    if (emulator == nullptr ||
        spc_load_spc(
            emulator,
            result.spc.data.data(),
            static_cast<long>(result.spc.data.size())
        ) != nullptr) {
        std::cerr << "Could not load the exported SPC\n";
        if (emulator != nullptr) {
            spc_delete(emulator);
        }
        return 1;
    }
    spc_clear_echo(emulator);
    std::vector<short> spcPcm(sampleCount);
    spc_play(emulator, static_cast<int>(sampleCount), spcPcm.data());
    spc_delete(emulator);

    std::vector<short> referencePcm(sampleCount, 0);
    if (!soundFontPath.empty()) {
        const midi2spc::SoundFontBank bank(soundFontPath);
        const midi2spc::Sf2PreviewPcm preview =
            midi2spc::Sf2MidiPreviewRenderer::render(
                bank,
                song,
                sampleRate
            );
        std::copy_n(
            preview.interleavedStereo.begin(),
            std::min(sampleCount, preview.interleavedStereo.size()),
            referencePcm.begin()
        );
        writeStereoWav(prefix + "_sf2.wav", referencePcm, sampleRate);
    }

    std::size_t clipped = 0;
    int spcPeak = 0;
    for (const short sample : spcPcm) {
        spcPeak = std::max(spcPeak, std::abs(static_cast<int>(sample)));
        clipped += (sample == 32767 || sample == -32768) ? 1 : 0;
    }
    std::cout << "SPC audio peak " << std::fixed << std::setprecision(4)
              << spcPeak / 32768.0 << " (clipped samples " << clipped
              << ")\n";
    writeStereoWav(prefix + "_spc.wav", spcPcm, sampleRate);
    std::ofstream spcOut(prefix + ".spc", std::ios::binary);
    spcOut.write(
        reinterpret_cast<const char*>(result.spc.data.data()),
        static_cast<std::streamsize>(result.spc.data.size())
    );
    std::cout << "Rendered " << seconds << " s to " << prefix
              << "_sf2.wav, " << prefix << "_spc.wav and "
              << prefix << ".spc\n";
    return 0;
}

// Analysis only: renders the adaptive preview of a song (the same pieces the
// app plays) stitched into one 32 kHz stereo WAV. Nothing is exported, and the
// ARAM budget does not limit the preview.
int runRenderPreviewWav(
    const std::string& songPath,
    const std::string& wavPath
) {
    constexpr int sampleRate = 32'000;
    midi2spc::OptimizerConfig config;
    applyCliOverrides(config);
    const midi2spc::SongIR song =
        midi2spc::loadSongAsSongIR(songPath, config);
    const std::int64_t duration = song.duration_ticks;
    const std::vector<midi2spc::PreviewSegment> segments =
        midi2spc::compilePreviewSegments(
            song,
            0,
            duration,
            config,
            bundledPackBank()
        );

    std::vector<short> stitched;
    std::size_t fitted = 0;
    std::size_t placeholder = 0;
    for (const midi2spc::PreviewSegment& segment : segments) {
        fitted += segment.fittedSamples ? 1 : 0;
        placeholder += segment.placeholder ? 1 : 0;
        std::cout << "  segment " << std::fixed << std::setprecision(2)
                  << segment.startSeconds << " s - " << segment.endSeconds
                  << " s" << (segment.fittedSamples ? " (lowered samples)" : "")
                  << (segment.placeholder ? " (placeholder)" : "")
                  << (segment.silent ? " (silent)" : "") << '\n';
        if (segment.silent) {
            const midi2spc::PreviewKeepWindow keep =
                midi2spc::previewKeepWindow(segment, sampleRate);
            stitched.insert(stitched.end(), 2 * keep.frames, static_cast<short>(0));
            continue;
        }
        const double renderSeconds = std::max(
            0.02,
            segment.renderEndSeconds - segment.renderStartSeconds
        );
        const auto frames = static_cast<std::size_t>(
            std::ceil(renderSeconds * sampleRate)
        );
        SNES_SPC* emulator = spc_new();
        if (emulator == nullptr ||
            spc_load_spc(
                emulator,
                segment.spc.data(),
                static_cast<long>(segment.spc.size())
            ) != nullptr) {
            if (emulator != nullptr) {
                spc_delete(emulator);
            }
            std::cerr << "Could not load a preview segment\n";
            return 1;
        }
        spc_clear_echo(emulator);
        std::vector<short> piece(frames * 2);
        spc_play(emulator, static_cast<int>(piece.size()), piece.data());
        spc_delete(emulator);
        // Only the window belongs to this segment; the lead-in and tail
        // overlap the neighbouring segments.
        const midi2spc::PreviewKeepWindow keep =
            midi2spc::previewKeepWindow(segment, sampleRate);
        const std::size_t from = std::min(keep.offsetFrames, frames);
        const std::size_t count = std::min(keep.frames, frames - from);
        stitched.insert(
            stitched.end(),
            piece.begin() + static_cast<std::ptrdiff_t>(2 * from),
            piece.begin() + static_cast<std::ptrdiff_t>(2 * (from + count))
        );
    }


    writeStereoWav(wavPath, stitched, sampleRate);
    std::cout << "Preview of " << songPath << ": " << segments.size()
              << " segments (" << fitted << " with lowered samples, "
              << placeholder << " placeholder), "
              << static_cast<double>(stitched.size()) / 2.0 / sampleRate
              << " s written to " << wavPath << '\n';
    return 0;
}

int main(int argc, char** argv) {
    bool show_stats = false;
    bool show_budget = false;
    bool exercise = false;
    bool auditFidelity = false;
    bool previewSearch = false;
    bool spcReport = false;
    bool auditPitch = false;
    bool drumBakeReport = false;
    std::string convertFontPath;
    std::string dumpTrackerPath;
    std::string dumpTrackerSamplesPath;
    std::string dumpTrackerIrPath;
    std::string renderPreviewWavPath;
    midi2spc::SoundFontConversionOptions convertOptions;
    std::string soundFontPath;
    std::string renderPrefix;
    std::string outputPath;
    bool detectEchoChannels = false;
    std::vector<std::string> midi_paths;

    for (int index = 1; index < argc; ++index) {
        const std::string argument = argv[index];
        if (argument == "--stats") {
            show_stats = true;
        } else if (argument == "--budget") {
            show_budget = true;
        } else if (argument == "--exercise") {
            exercise = true;
        } else if (argument == "--audit-fidelity") {
            auditFidelity = true;
        } else if (argument ==
                   "--preview-search") {
            previewSearch = true;
        } else if (argument == "--spc-report") {
            spcReport = true;
        } else if (argument == "--audit-pitch") {
            auditPitch = true;
        } else if (argument == "--drum-octave") {
            if (index + 1 >= argc) {
                std::cerr << "--drum-octave needs <midi key|all>:<octaves>\n";
                return 2;
            }
            cliOverrides.drumOctaveSpecs.push_back(argv[++index]);
        } else if (argument == "--drum-bake-report") {
            drumBakeReport = true;
        } else if (argument == "--bake-drums") {
            cliOverrides.bakeDrums = true;
        } else if (argument == "--drum-bake-budget") {
            if (index + 1 >= argc) {
                std::cerr << "--drum-bake-budget needs a byte count\n";
                return 2;
            }
            cliOverrides.drumBakeBudget = std::atoll(argv[++index]);
        } else if (argument == "--render-wav") {
            if (index + 1 >= argc) {
                std::cerr << "--render-wav needs an output prefix\n";
                return 2;
            }
            renderPrefix = argv[++index];
        } else if (argument == "--no-hardware-noise") {
            cliOverrides.noHardwareNoise = true;
        } else if (argument == "--tracker-min-rate") {
            if (index + 1 >= argc) {
                std::cerr << "--tracker-min-rate needs off, 16000, 8000, 6000 or 4000\n";
                return 2;
            }
            const std::string rate = argv[++index];
            if (rate == "off" || rate == "32000") {
                cliOverrides.trackerDownsampling = midi2spc::TrackerSampleDownsampling::Off;
            } else if (rate == "16000") {
                cliOverrides.trackerDownsampling = midi2spc::TrackerSampleDownsampling::High;
            } else if (rate == "8000") {
                cliOverrides.trackerDownsampling = midi2spc::TrackerSampleDownsampling::Balanced;
            } else if (rate == "6000") {
                cliOverrides.trackerDownsampling = midi2spc::TrackerSampleDownsampling::Compact;
            } else if (rate == "4000") {
                cliOverrides.trackerDownsampling = midi2spc::TrackerSampleDownsampling::Maximum;
            } else {
                std::cerr << "Unknown --tracker-min-rate: " << rate << '\n';
                return 2;
            }
        } else if (argument == "--smart-trim") {
            if (index + 1 >= argc) {
                std::cerr << "--smart-trim needs safe, balanced or aggressive\n";
                return 2;
            }
            const std::string level = argv[++index];
            if (level == "safe") {
                cliOverrides.smartTrim = midi2spc::SmartTrimLevel::Safe;
            } else if (level == "balanced") {
                cliOverrides.smartTrim = midi2spc::SmartTrimLevel::Balanced;
            } else if (level == "aggressive") {
                cliOverrides.smartTrim = midi2spc::SmartTrimLevel::Aggressive;
            } else {
                std::cerr << "Unknown --smart-trim level: " << level << '\n';
                return 2;
            }
        } else if (argument == "--auto-bundled-samples") {
            cliOverrides.autoBundledSamples = true;
        } else if (argument == "--procedural-fallback") {
            cliOverrides.proceduralFallback = true;
        } else if (argument == "--all-voices") {
            cliOverrides.allVoices = true;
        } else if (argument == "--no-normalize") {
            cliOverrides.noNormalize = true;
        } else if (argument == "--per-voice") {
            cliOverrides.perVoiceSequence = true;
        } else if (argument == "--barebones") {
            cliOverrides.barebones = true;
        } else if (argument == "--first-layer-only") {
            cliOverrides.firstLayerOnly = true;
        } else if (argument == "--defer-encode") {
            cliOverrides.deferEncode = true;
        } else if (argument == "--dump-tracker-samples") {
            if (index + 1 >= argc) {
                std::cerr << "--dump-tracker-samples needs a file\n";
                return 2;
            }
            dumpTrackerSamplesPath = argv[++index];
        } else if (argument == "--render-preview-wav") {
            if (index + 1 >= argc) {
                std::cerr << "--render-preview-wav needs an output .wav\n";
                return 2;
            }
            renderPreviewWavPath = argv[++index];
        } else if (argument == "--dump-tracker-ir") {
            if (index + 1 >= argc) {
                std::cerr << "--dump-tracker-ir needs a file\n";
                return 2;
            }
            dumpTrackerIrPath = argv[++index];
        } else if (argument == "--dump-tracker") {
            if (index + 1 >= argc) {
                std::cerr << "--dump-tracker needs a file\n";
                return 2;
            }
            dumpTrackerPath = argv[++index];
        } else if (argument == "--convert-soundfont") {
            if (index + 1 >= argc) {
                std::cerr << "--convert-soundfont needs a path\n";
                return 2;
            }
            convertFontPath = argv[++index];
        } else if (argument == "--cache-dir") {
            if (index + 1 >= argc) {
                std::cerr << "--cache-dir needs a path\n";
                return 2;
            }
            cliOverrides.cacheDirectory = argv[++index];
        } else if (argument == "--velocities") {
            convertOptions.velocityLevels =
                index + 1 < argc ? std::atoi(argv[++index]) : 3;
        } else if (argument == "--melodic-rate") {
            convertOptions.melodicRateCap =
                index + 1 < argc ? std::atoi(argv[++index]) : 32'000;
        } else if (argument == "--percussion-rate") {
            convertOptions.percussionRateCap =
                index + 1 < argc ? std::atoi(argv[++index]) : 32'000;
        } else if (argument == "--workers") {
            convertOptions.workers =
                index + 1 < argc ? std::atoi(argv[++index]) : 0;
        } else if (argument == "--overwrite") {
            convertOptions.overwrite = true;
        } else if (argument == "--soundfont") {
            if (index + 1 >= argc) {
                std::cerr << "--soundfont needs a path\n";
                return 2;
            }
            soundFontPath = argv[++index];
        } else if (argument == "-o") {
            if (index + 1 >= argc) {
                std::cerr << "-o needs an output path\n";
                return 2;
            }
            outputPath = argv[++index];
        } else if (argument == "--detect-echo-channels") {
            detectEchoChannels = true;
        } else if (argument == "-h" || argument == "--help") {
            printUsage(argv[0]);
            return 0;
        } else if (argument.starts_with('-')) {
            std::cerr << "Unknown option: " << argument << '\n';
            printUsage(argv[0]);
            return 2;
        } else {
            midi_paths.push_back(argument);
        }
    }

    if (!dumpTrackerPath.empty()) {
        return runDumpTracker(dumpTrackerPath);
    }
    if (!dumpTrackerSamplesPath.empty()) {
        return runDumpTrackerSamples(dumpTrackerSamplesPath);
    }
    if (!dumpTrackerIrPath.empty()) {
        return runDumpTrackerIr(dumpTrackerIrPath);
    }
    if (!renderPreviewWavPath.empty()) {
        if (midi_paths.size() != 1) {
            std::cerr << "--render-preview-wav needs one song file\n";
            return 2;
        }
        try {
            return runRenderPreviewWav(
                midi_paths.front(),
                renderPreviewWavPath
            );
        } catch (const std::exception& error) {
            std::cerr << error.what() << '\n';
            return 1;
        }
    }

    if (!convertFontPath.empty()) {
        if (cliOverrides.cacheDirectory.empty()) {
            std::cerr << "--convert-soundfont needs --cache-dir\n";
            return 2;
        }
        try {
            convertOptions.smartTrim = cliOverrides.smartTrim;
            return runConvertSoundFont(
                convertFontPath,
                cliOverrides.cacheDirectory,
                convertOptions
            );
        } catch (const std::exception& error) {
            std::cerr << "Convert error: " << error.what() << '\n';
            return 1;
        }
    }

    if (midi_paths.empty()) {
        printUsage(argv[0]);
        return 2;
    }

    if (!renderPrefix.empty()) {
        if (midi_paths.size() != 1) {
            std::cerr << "--render-wav needs one MIDI file\n";
            return 2;
        }
        try {
            return runRenderWav(
                midi_paths.front(),
                soundFontPath,
                renderPrefix
            );
        } catch (const std::exception& error) {
            std::cerr << "Render error: "
                      << error.what() << '\n';
            return 1;
        }
    }

    if (drumBakeReport) {
        try {
            return runDrumBakeReport(midi_paths);
        } catch (const std::exception& error) {
            std::cerr << "Drum bake report error: "
                      << error.what() << '\n';
            return 1;
        }
    }

    if (spcReport) {
        try {
            return runSpcReport(midi_paths, soundFontPath);
        } catch (const std::exception& error) {
            std::cerr << "SPC report error: "
                      << error.what() << '\n';
            return 1;
        }
    }

    if (auditPitch) {
        try {
            return runPitchAudit(midi_paths, soundFontPath);
        } catch (const std::exception& error) {
            std::cerr << "Pitch audit error: "
                      << error.what() << '\n';
            return 1;
        }
    }

    if (exercise) {
        try {
            return runFunctionalExercise(midi_paths);
        } catch (const std::exception& error) {
            std::cerr << "Exercise error: "
                      << error.what() << '\n';
            return 1;
        }
    }
    if (auditFidelity) {
        try {
            return runFidelityAudit(midi_paths);
        } catch (const std::exception& error) {
            std::cerr << "Fidelity audit error: "
                      << error.what() << '\n';
            return 1;
        }
    }
    if (previewSearch) {
        try {
            return runPreviewSearch(
                midi_paths
            );
        } catch (const std::exception& error) {
            std::cerr << "Preview search error: "
                      << error.what() << '\n';
            return 1;
        }
    }

    if (midi_paths.size() == 1 &&
        (!outputPath.empty() ||
         midi2spc::isTrackerSongPath(midi_paths.front()))) {
        // Tracker modules always compile. A MIDI file compiles only with -o,
        // so the MIDI summary below stays as it was.
        const std::string& input = midi_paths.front();
        std::string output = outputPath;
        if (output.empty()) {
            output = std::filesystem::path(input)
                         .replace_extension(".spc")
                         .string();
        }
        midi2spc::OptimizerConfig config;
        config.detectEchoChannels = detectEchoChannels;
        return runCompileToSpc(input, output, config);
    }
    if (midi_paths.size() > 1) {
        std::cerr << "Only one MIDI file may be specified.\n";
        printUsage(argv[0]);
        return 2;
    }
    const std::string& midi_path = midi_paths.front();

    try {
        const midi2spc::SongIR song = midi2spc::parseMidiFile(midi_path);

        std::size_t note_count = 0;
        for (const midi2spc::Track& track : song.tracks) {
            note_count += track.notes.size();
        }

        std::cout
            << "Source: " << song.source_path << '\n'
            << "TPQ: " << song.ticks_per_quarter_note << '\n'
            << "Duration ticks: " << song.duration_ticks << '\n'
            << "Tracks: " << song.tracks.size() << '\n'
            << "Notes: " << note_count << '\n'
            << "Tempo events: " << song.tempo_events.size() << '\n'
            << "Time signatures: " << song.time_signatures.size() << '\n'
            << "Sustain spans: " << song.sustain_spans.size() << '\n';

        if (show_stats) {
            const midi2spc::PolyphonyStats stats =
                midi2spc::calculatePolyphony(song);
            std::cout << std::fixed << std::setprecision(4)
                      << "Max simultaneous notes: "
                      << stats.max_simultaneous_notes << '\n'
                      << "Average voice density: "
                      << stats.average_voice_density << '\n';
        }

        if (show_budget) {
            midi2spc::AramBudget budget;
            std::cout
                << "ARAM budget: 0 / " << midi2spc::AramBudget::capacity
                << " bytes (remaining "
                << budget.remaining() << ")\n";
        }
    } catch (const std::exception& error) {
        std::cerr << "Error: " << error.what() << '\n';
        return 1;
    }

    return 0;
}
