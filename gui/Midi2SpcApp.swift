import AppKit
import AVFoundation
import SwiftUI
import UniformTypeIdentifiers

// Extensions the song loader reads. Tracker modules are the last four.
private let trackerSongExtensions: Set<String> = ["mod", "s3m", "xm", "it"]
private let supportedSongExtensions: Set<String> =
    trackerSongExtensions.union(["mid", "midi"])

// How far tracker samples may be downsampled, by the lowest rate they keep.
// Off keeps every sample at full rate. The S-DSP pitch ceiling still applies.
enum TrackerSampleDownsampling: String, CaseIterable, Identifiable {
    case off
    case high
    case balanced
    case compact
    case maximum

    var id: String { rawValue }

    var label: String {
        switch self {
        case .off: return "Off (Full Rate)"
        case .high: return "High Quality (16 kHz min)"
        case .balanced: return "Balanced (8 kHz min, default)"
        case .compact: return "Compact (6 kHz min)"
        case .maximum: return "Maximum Fit (4 kHz min)"
        }
    }

    // Matches the order of the core's TrackerSampleDownsampling.
    var bridgeValue: Int {
        switch self {
        case .off: return 0
        case .high: return 1
        case .balanced: return 2
        case .compact: return 3
        case .maximum: return 4
        }
    }
}

@MainActor
final class OptimizerConfig: ObservableObject {
    init() {
        soundFontPath =
            OptimizerConfig.defaultSoundFontPath()
    }

    private static func defaultSoundFontPath() -> String {
        if let saved =
            UserDefaults.standard.string(
                forKey: "Midi2Spc.soundFontPath"
            ),
           FileManager.default.fileExists(
                atPath: saved
           ) {
            return saved
        }
        return Bundle.main.url(
            forResource: "GeneralUser-GS",
            withExtension: "sf2",
            subdirectory: "SoundFonts"
        )?.path ?? ""
    }

    @Published var stage1Enabled = true
    @Published var preserveTiming = true
    @Published var quantizeEnabled = false
    @Published var quantization: Quantization = .sixteenth

    @Published var stage2Enabled = true
    @Published var optimizeVoices = true
    @Published var removeEmptyTracks = true
    @Published var targetPolyphony = 8.0

    @Published var enableSampleMerging = true
    @Published var chordTickTolerance = 10
    @Published var minChordOccurrences = 3
    @Published var allowPitchShiftedChordReuse = true
    @Published var defaultMergedSampleBytes = 2048
    @Published var voicePriorityMode: VoicePriorityMode = .melodyHighest
    @Published var enableSmartVoiceStealing = true
    @Published var dropInnerChordTonesFirst = true
    @Published var useAllAvailableVoices = false
    @Published var playAllSoundFontLayers = true
    @Published var enableDynamicVoiceAllocation = true
    @Published var sustainTailTruncationThreshold = 6
    @Published var extractHardwareEcho = true
    @Published var maxEchoDelay = 15
    @Published var detectEchoChannels = false
    @Published var trackerSampleDownsampling: TrackerSampleDownsampling = .balanced
    @Published var enableHocketChannelPacking = true
    @Published var minHocketGapMs = 15
    @Published var useUniversalPlaceholderBrr = false
    @Published var enableSampleCountReduction = false
    @Published var maxAllowedSamples = 64
    @Published var shareSamplesAcrossSimilarGmPrograms = true
    @Published var disableChordBakingWhenSampleLimited = true
    @Published var disabledTrackIndices: Set<Int> = []
    @Published var enableParallelConversion = true
    @Published var maxWorkerThreads = 0
    @Published var mutedDrumNotes: Set<Int> = []
    @Published var disableMelodicNotes = false
    @Published var disablePercussionNotes = false
    @Published var drumTrackOverrides: [Int: Bool] = [:]
    @Published var trackSampleAssignments: [Int: String] = [:]
    @Published var enableSequenceCompression = true
    @Published var targetPpq = 48
    @Published var extractSubroutines = true
    @Published var enableTransposedSubroutines = true
    @Published var thinContinuousControllers = true
    @Published var autoAssignBundledSamples = false
    // Replaces SoundFont melodic notes of the procedural GM programs with their
    // procedural sample when the BRR pool does not fit ARAM.
    @Published var proceduralFallback = false
    @Published var enableDynamicSampleOctaves = false
    @Published var trackOctaveOffsets: [Int: Int] = [:]
    @Published var drumOctaveOffsets: [Int: Int] = [:]
    // Per-row sample rate caps in Hz. A missing entry keeps the native rate.
    @Published var trackSampleRateCaps: [Int: Int] = [:]
    @Published var drumSampleRateCaps: [Int: Int] = [:]
    @Published var soundFontPath = ""
    @Published var useSoundFontForSpc = false
    // Reuse converted SoundFont samples from the cache when they match.
    @Published var useSoundFontCache = true
    // Turns optional optimizations off when the song fits ARAM as-is, and on
    // when it does not, each time a MIDI file is opened.
    @Published var autoFitToAram = true
    @Published var soundFontMelodicSampleRate = 32_000
    @Published var soundFontPercussionSampleRate = 32_000
    @Published var splitIntoParts = false
    @Published var splitPartCount = 2
    @Published var splitMode: SplitMode = .capacity
    @Published var splitPartLengthsSeconds: [Double] = []
    @Published var splitPartLengthsBars: [Int] = []
    @Published var mergedTrackTargets: [Int: Int] = [:]
    @Published var drumSampleAssignments: [Int: String] = [:]
    @Published var disabledTrackEffects: [Int: Set<Int>] = [:]
    @Published var isolatedPartStartTick = -1
    @Published var isolatedPartEndTick = -1
    @Published var enableDrumBaking = false
    @Published var drumBakeBudgetBytes = 16_384
    @Published var drumBakeMinHits = 5
    @Published var drumBakeWindowTicks = 15
    @Published var drumBakeDbStep = 2.5
    @Published var drumBakeSampleRate = 16_000
    @Published var smartSampleTrim = false
    // 0 = Safe, 1 = Balanced, 2 = Aggressive.
    @Published var smartSampleTrimLevel = 0

    enum SplitMode: String, CaseIterable, Identifiable, Codable {
        case capacity = "Maximum Capacity"
        case equal = "Equal Parts"
        case time = "Time (seconds)"
        case bars = "Measures / Bars"

        var id: String { rawValue }
        var bridgeValue: Int {
            switch self {
            case .capacity: return 3
            case .equal: return 0
            case .time: return 1
            case .bars: return 2
            }
        }
    }

    enum Quantization: String, CaseIterable, Identifiable, Codable {
        case quarter = "1/4"
        case eighth = "1/8"
        case sixteenth = "1/16"

        var id: String { rawValue }
    }

    enum VoicePriorityMode: String, CaseIterable, Identifiable, Codable {
        case melodyHighest = "Melody Highest"
        case bassLowest = "Bass Lowest"
        case perTrackWeight = "Per-Track Weight"

        var id: String { rawValue }

        var bridgeValue: Int {
            switch self {
            case .melodyHighest: return 0
            case .bassLowest: return 1
            case .perTrackWeight: return 2
            }
        }
    }

    func apply(_ document: OptimizerConfigDocument) {
        stage1Enabled = document.stage1Enabled
        preserveTiming = document.preserveTiming
        quantizeEnabled = document.quantizeEnabled
        quantization = document.quantization
        stage2Enabled = document.stage2Enabled
        optimizeVoices = document.optimizeVoices
        removeEmptyTracks = document.removeEmptyTracks
        targetPolyphony = document.targetPolyphony
        enableSampleMerging = document.enableSampleMerging
        chordTickTolerance = document.chordTickTolerance
        minChordOccurrences = document.minChordOccurrences
        allowPitchShiftedChordReuse = document.allowPitchShiftedChordReuse
        defaultMergedSampleBytes = document.defaultMergedSampleBytes
        voicePriorityMode = document.voicePriorityMode
        enableSmartVoiceStealing = document.enableSmartVoiceStealing
        dropInnerChordTonesFirst = document.dropInnerChordTonesFirst
        useAllAvailableVoices =
            document.useAllAvailableVoices ?? false
        playAllSoundFontLayers =
            document.playAllSoundFontLayers ?? true
        enableDynamicVoiceAllocation =
            document.enableDynamicVoiceAllocation ??
            true
        sustainTailTruncationThreshold =
            min(8, max(1, document.sustainTailTruncationThreshold))
        extractHardwareEcho = document.extractHardwareEcho
        maxEchoDelay = min(15, max(0, document.maxEchoDelay))
        detectEchoChannels = document.detectEchoChannels ?? false
        trackerSampleDownsampling = TrackerSampleDownsampling(
            rawValue: document.trackerSampleDownsampling ?? ""
        ) ?? .balanced
        enableHocketChannelPacking = document.enableHocketChannelPacking
        minHocketGapMs = min(100, max(0, document.minHocketGapMs))
        useUniversalPlaceholderBrr =
            document.useUniversalPlaceholderBrr ?? false
        enableSampleCountReduction =
            document.enableSampleCountReduction ?? false
        maxAllowedSamples =
            min(256, max(
                8,
                document.maxAllowedSamples ?? 64
            ))
        shareSamplesAcrossSimilarGmPrograms =
            document.shareSamplesAcrossSimilarGmPrograms ?? true
        disableChordBakingWhenSampleLimited =
            document.disableChordBakingWhenSampleLimited ?? true
        disabledTrackIndices =
            Set(document.disabledTrackIndices ?? [])
        enableParallelConversion =
            document.enableParallelConversion ?? true
        maxWorkerThreads =
            max(0, min(
                ProcessInfo.processInfo.processorCount,
                document.maxWorkerThreads ?? 0
            ))
        mutedDrumNotes =
            Set(document.mutedDrumNotes ?? [])
        disableMelodicNotes = document.disableMelodicNotes ?? false
        disablePercussionNotes = document.disablePercussionNotes ?? false
        drumTrackOverrides =
            Dictionary(
                uniqueKeysWithValues:
                    (document.drumTrackOverrides ?? [:]).compactMap {
                        guard let index = Int($0.key) else {
                            return nil
                        }
                        return (index, $0.value)
                    }
            )
        trackSampleAssignments =
            Dictionary(
                uniqueKeysWithValues:
                    (document.trackSampleAssignments ?? [:])
                        .compactMap {
                            guard let index = Int($0.key) else {
                                return nil
                            }
                            return (index, $0.value)
                        }
            )
        enableSequenceCompression =
            document.enableSequenceCompression ?? true
        targetPpq =
            [24, 48, 96].contains(
                document.targetPpq ?? 48
            ) ? (document.targetPpq ?? 48) : 48
        extractSubroutines =
            document.extractSubroutines ?? true
        enableTransposedSubroutines =
            document.enableTransposedSubroutines ?? true
        thinContinuousControllers =
            document.thinContinuousControllers ?? true
        autoAssignBundledSamples =
            document.autoAssignBundledSamples ??
            false
        proceduralFallback =
            document.proceduralFallback ?? false
        enableDynamicSampleOctaves =
            document.enableDynamicSampleOctaves ??
            false
        trackOctaveOffsets =
            Dictionary(
                uniqueKeysWithValues:
                    (document.trackOctaveOffsets ??
                     [:]).compactMap {
                        guard let track =
                            Int($0.key) else {
                            return nil
                        }
                        return (
                            track,
                            min(4, max(-4, $0.value))
                        )
                    }
            )
        drumOctaveOffsets =
            Dictionary(
                uniqueKeysWithValues:
                    (document.drumOctaveOffsets ??
                     [:]).compactMap {
                        guard let note =
                            Int($0.key) else {
                            return nil
                        }
                        return (
                            note,
                            min(4, max(-4, $0.value))
                        )
                    }
            )
        trackSampleRateCaps =
            OptimizerConfig.sampleRateCaps(
                document.trackSampleRateCaps ?? [:]
            )
        drumSampleRateCaps =
            OptimizerConfig.sampleRateCaps(
                document.drumSampleRateCaps ?? [:]
            )
        soundFontPath =
            document.soundFontPath?.isEmpty ==
                false
            ? (document.soundFontPath ?? "")
            : OptimizerConfig
                .defaultSoundFontPath()
        useSoundFontForSpc =
            document.useSoundFontForSpc ?? false
        soundFontMelodicSampleRate =
            min(48_000, max(
                4_000,
                document
                    .soundFontMelodicSampleRate
                    ?? 16_000
            ))
        soundFontPercussionSampleRate =
            min(48_000, max(
                4_000,
                document
                    .soundFontPercussionSampleRate
                    ?? 22_050
            ))
        splitIntoParts =
            document.splitIntoParts ?? false
        splitPartCount =
            min(99, max(
                1,
                document.splitPartCount ?? 2
            ))
        splitMode =
            document.splitMode ?? .capacity
        splitPartLengthsSeconds =
            document.splitPartLengthsSeconds ?? []
        splitPartLengthsBars =
            document.splitPartLengthsBars ?? []
        mergedTrackTargets =
            Dictionary(
                uniqueKeysWithValues:
                    (document
                        .mergedTrackTargets ?? [:])
                        .compactMap {
                            guard let source =
                                Int($0.key) else {
                                return nil
                            }
                            return (source, $0.value)
                        }
            )
        drumSampleAssignments =
            Dictionary(
                uniqueKeysWithValues:
                    (document
                        .drumSampleAssignments ?? [:])
                        .compactMap {
                            guard let note =
                                Int($0.key) else {
                                return nil
                            }
                            return (note, $0.value)
                        }
            )
        disabledTrackEffects =
            Dictionary(
                uniqueKeysWithValues:
                    (document
                        .disabledTrackEffects ?? [:])
                        .compactMap {
                            guard let track =
                                Int($0.key) else {
                                return nil
                            }
                            return (
                                track,
                                Set($0.value)
                            )
                        }
            )
        isolatedPartStartTick =
            document.isolatedPartStartTick ??
            -1
        isolatedPartEndTick =
            document.isolatedPartEndTick ??
            -1
        enableDrumBaking =
            document.enableDrumBaking ?? false
        drumBakeBudgetBytes =
            min(65_536, max(
                0,
                document.drumBakeBudgetBytes ?? 16_384
            ))
        drumBakeMinHits =
            min(20, max(
                2,
                document.drumBakeMinHits ?? 5
            ))
        drumBakeWindowTicks =
            min(60, max(
                0,
                document.drumBakeWindowTicks ?? 15
            ))
        drumBakeDbStep =
            min(6, max(
                0.5,
                document.drumBakeDbStep ?? 2.5
            ))
        drumBakeSampleRate =
            [16_000, 22_050, 32_000].contains(
                document.drumBakeSampleRate ?? 16_000
            ) ? (document.drumBakeSampleRate ?? 16_000)
            : 16_000
        smartSampleTrim =
            document.smartSampleTrim ?? false
        smartSampleTrimLevel =
            min(2, max(
                0,
                document.smartSampleTrimLevel ?? 0
            ))
    }

    func document() -> OptimizerConfigDocument {
        OptimizerConfigDocument(
            stage1Enabled: stage1Enabled,
            preserveTiming: preserveTiming,
            quantizeEnabled: quantizeEnabled,
            quantization: quantization,
            stage2Enabled: stage2Enabled,
            optimizeVoices: optimizeVoices,
            removeEmptyTracks: removeEmptyTracks,
            targetPolyphony: targetPolyphony,
            enableSampleMerging: enableSampleMerging,
            chordTickTolerance: chordTickTolerance,
            minChordOccurrences: minChordOccurrences,
            allowPitchShiftedChordReuse: allowPitchShiftedChordReuse,
            defaultMergedSampleBytes: defaultMergedSampleBytes,
            voicePriorityMode: voicePriorityMode,
            enableSmartVoiceStealing: enableSmartVoiceStealing,
            dropInnerChordTonesFirst: dropInnerChordTonesFirst,
            useAllAvailableVoices:
                useAllAvailableVoices,
            playAllSoundFontLayers:
                playAllSoundFontLayers,
            enableDynamicVoiceAllocation:
                enableDynamicVoiceAllocation,
            sustainTailTruncationThreshold:
                sustainTailTruncationThreshold,
            extractHardwareEcho: extractHardwareEcho,
            maxEchoDelay: maxEchoDelay,
            detectEchoChannels: detectEchoChannels,
            trackerSampleDownsampling: trackerSampleDownsampling.rawValue,
            enableHocketChannelPacking: enableHocketChannelPacking,
            minHocketGapMs: minHocketGapMs,
            useUniversalPlaceholderBrr:
                useUniversalPlaceholderBrr,
            enableSampleCountReduction:
                enableSampleCountReduction,
            maxAllowedSamples: maxAllowedSamples,
            shareSamplesAcrossSimilarGmPrograms:
                shareSamplesAcrossSimilarGmPrograms,
            disableChordBakingWhenSampleLimited:
                disableChordBakingWhenSampleLimited,
            disabledTrackIndices:
                disabledTrackIndices.sorted(),
            enableParallelConversion:
                enableParallelConversion,
            maxWorkerThreads: maxWorkerThreads,
            mutedDrumNotes: mutedDrumNotes.sorted(),
            drumTrackOverrides: Dictionary(
                uniqueKeysWithValues:
                    drumTrackOverrides.map {
                        (String($0.key), $0.value)
                    }
            ),
            trackSampleAssignments: Dictionary(
                uniqueKeysWithValues:
                    trackSampleAssignments.map {
                        (String($0.key), $0.value)
                    }
            ),
            enableSequenceCompression:
                enableSequenceCompression,
            targetPpq: targetPpq,
            extractSubroutines: extractSubroutines,
            enableTransposedSubroutines:
                enableTransposedSubroutines,
            thinContinuousControllers:
                thinContinuousControllers,
            autoAssignBundledSamples:
                autoAssignBundledSamples,
            proceduralFallback:
                proceduralFallback,
            enableDynamicSampleOctaves:
                enableDynamicSampleOctaves,
            trackOctaveOffsets:
                Dictionary(
                    uniqueKeysWithValues:
                        trackOctaveOffsets.map {
                            (
                                String($0.key),
                                $0.value
                            )
                        }
                ),
            drumOctaveOffsets:
                Dictionary(
                    uniqueKeysWithValues:
                        drumOctaveOffsets.map {
                            (
                                String($0.key),
                                $0.value
                            )
                        }
                ),
            soundFontPath: soundFontPath,
            useSoundFontForSpc:
                useSoundFontForSpc,
            soundFontMelodicSampleRate:
                soundFontMelodicSampleRate,
            soundFontPercussionSampleRate:
                soundFontPercussionSampleRate,
            splitIntoParts: splitIntoParts,
            splitPartCount: splitPartCount,
            splitMode: splitMode,
            splitPartLengthsSeconds:
                splitPartLengthsSeconds,
            splitPartLengthsBars:
                splitPartLengthsBars,
            mergedTrackTargets:
                Dictionary(
                    uniqueKeysWithValues:
                        mergedTrackTargets.map {
                            (String($0.key), $0.value)
                        }
                ),
            drumSampleAssignments:
                Dictionary(
                    uniqueKeysWithValues:
                        drumSampleAssignments.map {
                            (String($0.key), $0.value)
                        }
                ),
            disabledTrackEffects:
                Dictionary(
                    uniqueKeysWithValues:
                        disabledTrackEffects.map {
                            (
                                String($0.key),
                                $0.value.sorted()
                            )
                        }
                ),
            isolatedPartStartTick:
                isolatedPartStartTick,
            isolatedPartEndTick:
                isolatedPartEndTick,
            enableDrumBaking: enableDrumBaking,
            drumBakeBudgetBytes: drumBakeBudgetBytes,
            drumBakeMinHits: drumBakeMinHits,
            drumBakeWindowTicks: drumBakeWindowTicks,
            drumBakeDbStep: drumBakeDbStep,
            drumBakeSampleRate: drumBakeSampleRate,
            smartSampleTrim: smartSampleTrim,
            smartSampleTrimLevel: smartSampleTrimLevel,
            trackSampleRateCaps:
                Dictionary(
                    uniqueKeysWithValues:
                        trackSampleRateCaps.map {
                            (String($0.key), $0.value)
                        }
                ),
            drumSampleRateCaps:
                Dictionary(
                    uniqueKeysWithValues:
                        drumSampleRateCaps.map {
                            (String($0.key), $0.value)
                        }
                ),
            disableMelodicNotes: disableMelodicNotes,
            disablePercussionNotes: disablePercussionNotes
        )
    }

    // Keeps only the rates the sample rate menus offer.
    static func sampleRateCaps(
        _ caps: [String: Int]
    ) -> [Int: Int] {
        let allowed: Set<Int> = [32_000, 22_050, 16_000, 8_000]
        return Dictionary(
            uniqueKeysWithValues:
                caps.compactMap { key, hz in
                    guard let index = Int(key),
                          allowed.contains(hz) else {
                        return nil
                    }
                    return (index, hz)
                }
        )
    }
}

struct OptimizerConfigDocument: Codable {
    let stage1Enabled: Bool
    let preserveTiming: Bool
    let quantizeEnabled: Bool
    let quantization: OptimizerConfig.Quantization
    let stage2Enabled: Bool
    let optimizeVoices: Bool
    let removeEmptyTracks: Bool
    let targetPolyphony: Double
    let enableSampleMerging: Bool
    let chordTickTolerance: Int
    let minChordOccurrences: Int
    let allowPitchShiftedChordReuse: Bool
    let defaultMergedSampleBytes: Int
    let voicePriorityMode: OptimizerConfig.VoicePriorityMode
    let enableSmartVoiceStealing: Bool
    let dropInnerChordTonesFirst: Bool
    let useAllAvailableVoices: Bool?
    let playAllSoundFontLayers: Bool?
    let enableDynamicVoiceAllocation: Bool?
    let sustainTailTruncationThreshold: Int
    let extractHardwareEcho: Bool
    let maxEchoDelay: Int
    let detectEchoChannels: Bool?
    let trackerSampleDownsampling: String?
    let enableHocketChannelPacking: Bool
    let minHocketGapMs: Int
    let useUniversalPlaceholderBrr: Bool?
    let enableSampleCountReduction: Bool?
    let maxAllowedSamples: Int?
    let shareSamplesAcrossSimilarGmPrograms: Bool?
    let disableChordBakingWhenSampleLimited: Bool?
    let disabledTrackIndices: [Int]?
    let enableParallelConversion: Bool?
    let maxWorkerThreads: Int?
    let mutedDrumNotes: [Int]?
    let drumTrackOverrides: [String: Bool]?
    let trackSampleAssignments: [String: String]?
    let enableSequenceCompression: Bool?
    let targetPpq: Int?
    let extractSubroutines: Bool?
    let enableTransposedSubroutines: Bool?
    let thinContinuousControllers: Bool?
    let autoAssignBundledSamples: Bool?
    let proceduralFallback: Bool?
    let enableDynamicSampleOctaves: Bool?
    let trackOctaveOffsets: [String: Int]?
    let drumOctaveOffsets: [String: Int]?
    let soundFontPath: String?
    let useSoundFontForSpc: Bool?
    let soundFontMelodicSampleRate: Int?
    let soundFontPercussionSampleRate: Int?
    let splitIntoParts: Bool?
    let splitPartCount: Int?
    let splitMode: OptimizerConfig.SplitMode?
    let splitPartLengthsSeconds: [Double]?
    let splitPartLengthsBars: [Int]?
    let mergedTrackTargets: [String: Int]?
    let drumSampleAssignments: [String: String]?
    let disabledTrackEffects: [String: [Int]]?
    let isolatedPartStartTick: Int?
    let isolatedPartEndTick: Int?
    let enableDrumBaking: Bool?
    let drumBakeBudgetBytes: Int?
    let drumBakeMinHits: Int?
    let drumBakeWindowTicks: Int?
    let drumBakeDbStep: Double?
    let drumBakeSampleRate: Int?
    let smartSampleTrim: Bool?
    let smartSampleTrimLevel: Int?
    let trackSampleRateCaps: [String: Int]?
    let drumSampleRateCaps: [String: Int]?
    let disableMelodicNotes: Bool?
    let disablePercussionNotes: Bool?
}

enum OptimizerPreset: String, CaseIterable, Identifiable {
    case timFollin = "Tim Follin Dense Polyphony"
    case squareRpg = "Square RPG Orchestral"
    case safe = "Minimal ARAM / Safe"
    case custom = "Custom"

    var id: String { rawValue }
}

enum PreviewMonitorMode: String, CaseIterable, Identifiable {
    case original = "A: Original SF2"
    case compacted = "B: SNES SPC700"

    var id: String { rawValue }
}

enum AudioExportSource: String, CaseIterable, Identifiable {
    case original
    case spc
    case both

    var id: String { rawValue }

    var label: String {
        switch self {
        case .original: return "Original (module or SoundFont render)"
        case .spc: return "SPC converted"
        case .both: return "Both (two files)"
        }
    }
}

enum AudioExportFormat: String, CaseIterable, Identifiable {
    case wav
    case mp3

    var id: String { rawValue }

    var label: String {
        switch self {
        case .wav: return "WAV (32 kHz, 16-bit stereo)"
        case .mp3: return "MP3 (256 kbps, stereo)"
        }
    }
}

@MainActor
final class AppState: ObservableObject {
    @Published var analysis: Midi2SpcAnalysis?
    @Published var diagnosticsVisible = true
    @Published var isDropTargeted = false
    @Published var alertMessage: String? {
        didSet {
            if let alertMessage, alertMessage != oldValue {
                SessionLog.shared.log("alert", alertMessage)
            }
        }
    }
    @Published var isPreviewPlaying = false
    @Published var showExportAudioSheet = false
    // S-DSP voices (0–7) silenced in the SPC monitor, so a defect can be isolated by ear.
    @Published var mutedVoices: Set<Int> = []
    @Published var autoFitStatus = ""
    @Published var isPreviewLoading = false
    @Published var optimizer = OptimizerConfig()
    @Published var selectedPreset: OptimizerPreset = .custom
    @Published var selectedSampleTracks: Set<Int> = []
    @Published var selectedDrumNotes: Set<Int> = []
    @Published var previewMonitorMode:
        PreviewMonitorMode = .compacted
    @Published var playingTrackIndex: Int?
    @Published var playingSplitPartIndex: Int?
    // Where full-song playback starts, in seconds. Set by clicking the S-DSP timeline while stopped.
    @Published var playbackStartSeconds = 0.0
    // SoundFont presets and their samples, for the SoundFont sample menus.
    @Published private(set) var soundFontCatalog: [SoundFontPresetOption] = []
    @Published private(set) var soundFontSampleNameByIndex: [Int: String] = [:]
    private var soundFontCatalogPath = ""
    // Per-row progress of a song SoundFont conversion, keyed "track:<n>" or "drum:<note>".
    @Published var rowProgress: [String: Double] = [:]
    @Published var isConvertingSamples = false
    @Published var soundFontConversionStatus = ""
    @Published var activeTaskTitle: String?
    private var runningTaskTitles: [String] = []
    var loadedMidiURL: URL?
    // Option values as of the last log line, keyed like the config document.
    private var loggedOptions: [String: Any] = [:]
    private var loggedSoundFontPath = ""
    private let previewEngine = AVAudioEngine()
    private let previewPlayer = AVAudioPlayerNode()
    private var previewPcm: Data?
    private var originalPreviewPcm: Data?
    private var compactedPreviewPcm: Data?
    // Live SPC monitor: the compiled segments for the analysis they were built from, and the running playback.
    private var liveProgram: Midi2SpcLiveProgram?
    private var liveProgramSource: Midi2SpcAnalysis?
    private var livePlayback: Midi2SpcLivePlayback?
    private var liveSourceNode: AVAudioSourceNode?
    private var liveTimer: Timer?
    private var previewOffsetFrames = 0
    private var previewStartedAt = 0.0
    private var analysisRevision = 0
    // Analysis runs one at a time. Changes made while one runs set
    // analysisQueued, and the newest settings are analyzed when it finishes.
    private var analysisInFlight = false
    private var analysisQueued = false
    private var previewLoadRevision = 0
    private var liveRefreshTask: Task<Void, Never>?

    init(
        initialMidiURL: URL? = nil,
        initialConfig:
            OptimizerConfigDocument? = nil,
        isolatedStartTick: Int? = nil,
        isolatedEndTick: Int? = nil
    ) {
        previewEngine.attach(previewPlayer)
        if let initialConfig {
            optimizer.apply(initialConfig)
        }
        if let isolatedStartTick,
           let isolatedEndTick {
            optimizer.splitIntoParts = false
            optimizer
                .isolatedPartStartTick =
                isolatedStartTick
            optimizer
                .isolatedPartEndTick =
                isolatedEndTick
        }
        loadedMidiURL = initialMidiURL
        loggedOptions = optionSnapshot()
        if initialMidiURL != nil {
            runAutoFit()
        }
    }

    func openMIDI() {
        let panel = NSOpenPanel()
        panel.allowsMultipleSelection = false
        panel.canChooseDirectories = false
        panel.canChooseFiles = true
        panel.allowedContentTypes = supportedSongExtensions
            .sorted()
            .compactMap { UTType(filenameExtension: $0) }
        NSApp.activate(ignoringOtherApps: true)
        guard panel.runModal() == .OK,
              let url = panel.url else {
            return
        }
        openMIDI(url: url)
    }

    var loadedSongIsTracker: Bool {
        guard let loadedMidiURL else {
            return false
        }
        return trackerSongExtensions.contains(
            loadedMidiURL.pathExtension.lowercased()
        )
    }

    func openMIDI(url: URL) {
        isDropTargeted = false
        optimizer.isolatedPartStartTick = -1
        optimizer.isolatedPartEndTick = -1
        loadedMidiURL = url
        SessionLog.shared.log(
            "midi",
            "load \(url.path) (\(SessionLog.sizeText(atPath: url.path)))"
        )
        stopPreview()
        runAutoFit()
    }

    // Checks whether the song fits ARAM with every optional optimization off,
    // then sets those optimizations to match. Settings that choose sample
    // sources (SoundFont, track and drum assignments) are never changed.
    func runAutoFit() {
        guard optimizer.autoFitToAram, let loadedMidiURL else {
            autoFitStatus = ""
            refreshAnalysis()
            return
        }
        let probeConfig = makeBridgeConfig()
        probeConfig.barebonesProbe = true
        let path = loadedMidiURL.path
        autoFitStatus = "Checking whether the song fits ARAM..."
        Task.detached {
            let fits: Bool
            do {
                let probe = try Midi2SpcBridge.analyzeMIDI(
                    atPath: path,
                    optimizerConfig: probeConfig
                )
                fits = probe.canExportSpc && !probe.exceedsAramBudget
            } catch {
                fits = false
            }
            await MainActor.run {
                self.applyAutoFit(fits: fits)
            }
        }
    }

    private func applyAutoFit(fits: Bool) {
        if fits {
            optimizer.enableSampleMerging = false
            optimizer.allowPitchShiftedChordReuse = false
            optimizer.useAllAvailableVoices = false
            optimizer.extractHardwareEcho = false
            optimizer.enableHocketChannelPacking = false
            optimizer.useUniversalPlaceholderBrr = false
            optimizer.enableSampleCountReduction = false
            optimizer.shareSamplesAcrossSimilarGmPrograms = false
            optimizer.disableChordBakingWhenSampleLimited = false
            optimizer.enableSequenceCompression = false
            optimizer.extractSubroutines = false
            optimizer.enableTransposedSubroutines = false
            optimizer.thinContinuousControllers = false
            optimizer.enableDynamicSampleOctaves = false
            optimizer.enableDrumBaking = false
            autoFitStatus =
                "Fits ARAM as-is: optional optimizations are off."
        } else {
            optimizer.enableSampleMerging = true
            optimizer.allowPitchShiftedChordReuse = true
            optimizer.extractHardwareEcho = true
            optimizer.enableHocketChannelPacking = true
            optimizer.enableSampleCountReduction = true
            optimizer.shareSamplesAcrossSimilarGmPrograms = true
            optimizer.disableChordBakingWhenSampleLimited = true
            optimizer.enableSequenceCompression = true
            optimizer.extractSubroutines = true
            optimizer.enableTransposedSubroutines = true
            optimizer.thinContinuousControllers = true
            autoFitStatus =
                "Does not fit ARAM as-is: best-effort optimizations are on."
        }
        selectedPreset = .custom
        SessionLog.shared.log("autofit", autoFitStatus)
        refreshAnalysis()
    }

    func makeBridgeConfig() -> Midi2SpcOptimizerConfig {
        let bridgeConfig = Midi2SpcOptimizerConfig()
        bridgeConfig.removeEmptyTracks =
            optimizer.removeEmptyTracks
        bridgeConfig.enableSampleMerging =
            optimizer.enableSampleMerging
        bridgeConfig.chordTickTolerance =
            optimizer.chordTickTolerance
        bridgeConfig.minChordOccurrences =
            optimizer.minChordOccurrences
        bridgeConfig.allowPitchShiftedChordReuse =
            optimizer.allowPitchShiftedChordReuse
        bridgeConfig.defaultMergedSampleBytes =
            optimizer.defaultMergedSampleBytes
        bridgeConfig.voicePriorityMode =
            optimizer.voicePriorityMode.bridgeValue
        bridgeConfig.enableSmartVoiceStealing =
            optimizer.enableSmartVoiceStealing
        bridgeConfig.dropInnerChordTonesFirst =
            optimizer.dropInnerChordTonesFirst
        bridgeConfig.useAllAvailableVoices =
            optimizer.useAllAvailableVoices
        bridgeConfig.playAllSoundFontLayers =
            optimizer.playAllSoundFontLayers
        bridgeConfig.enableDynamicVoiceAllocation =
            optimizer.enableDynamicVoiceAllocation
        bridgeConfig.sustainTailTruncationThreshold =
            optimizer.sustainTailTruncationThreshold
        bridgeConfig.extractHardwareEcho =
            optimizer.extractHardwareEcho
        bridgeConfig.maxEchoDelay =
            optimizer.maxEchoDelay
        bridgeConfig.detectEchoChannels =
            optimizer.detectEchoChannels
        bridgeConfig.trackerSampleDownsampling =
            optimizer.trackerSampleDownsampling.bridgeValue
        bridgeConfig.enableHocketChannelPacking =
            optimizer.enableHocketChannelPacking
        bridgeConfig.minHocketGapMs =
            optimizer.minHocketGapMs
        bridgeConfig.useUniversalPlaceholderBrr =
            optimizer.useUniversalPlaceholderBrr
        bridgeConfig.enableSampleCountReduction =
            optimizer.enableSampleCountReduction
        bridgeConfig.maxAllowedSamples =
            optimizer.maxAllowedSamples
        bridgeConfig.shareSamplesAcrossSimilarGmPrograms =
            optimizer.shareSamplesAcrossSimilarGmPrograms
        bridgeConfig.disableChordBakingWhenSampleLimited =
            optimizer.disableChordBakingWhenSampleLimited
        bridgeConfig.disabledTrackIndices =
            optimizer.disabledTrackIndices
                .sorted()
                .map(NSNumber.init(value:))
        bridgeConfig.enableParallelConversion =
            optimizer.enableParallelConversion
        bridgeConfig.maxWorkerThreads =
            optimizer.maxWorkerThreads
        bridgeConfig.mutedDrumNotes =
            optimizer.mutedDrumNotes
                .sorted()
                .map(NSNumber.init(value:))
        bridgeConfig.disableMelodicNotes = optimizer.disableMelodicNotes
        bridgeConfig.disablePercussionNotes = optimizer.disablePercussionNotes
        bridgeConfig.forcedDrumTrackIndices =
            optimizer.drumTrackOverrides
                .filter { $0.value }
                .keys
                .sorted()
                .map(NSNumber.init(value:))
        bridgeConfig.forcedMelodicTrackIndices =
            optimizer.drumTrackOverrides
                .filter { !$0.value }
                .keys
                .sorted()
                .map(NSNumber.init(value:))
        bridgeConfig.trackSampleAssignments =
            Dictionary(
                uniqueKeysWithValues:
                    optimizer.trackSampleAssignments.map {
                        (String($0.key), $0.value)
                    }
            )
        bridgeConfig.enableSequenceCompression =
            optimizer.enableSequenceCompression
        bridgeConfig.targetPpq =
            optimizer.targetPpq
        bridgeConfig.extractSubroutines =
            optimizer.extractSubroutines
        bridgeConfig.enableTransposedSubroutines =
            optimizer.enableTransposedSubroutines
        bridgeConfig.thinContinuousControllers =
            optimizer.thinContinuousControllers
        bridgeConfig.autoAssignBundledSamples =
            optimizer.autoAssignBundledSamples
        bridgeConfig.proceduralFallback =
            optimizer.proceduralFallback
        bridgeConfig.enableDynamicSampleOctaves =
            optimizer.enableDynamicSampleOctaves
        bridgeConfig.trackOctaveOffsets =
            Dictionary(
                uniqueKeysWithValues:
                    optimizer.trackOctaveOffsets.map {
                        (
                            String($0.key),
                            NSNumber(
                                value: $0.value
                            )
                        )
                    }
            )
        bridgeConfig.drumOctaveOffsets =
            Dictionary(
                uniqueKeysWithValues:
                    optimizer.drumOctaveOffsets.map {
                        (
                            String($0.key),
                            NSNumber(
                                value: $0.value
                            )
                        )
                    }
            )
        bridgeConfig.soundFontPath =
            optimizer.soundFontPath
        bridgeConfig.soundFontCacheDirectory =
            optimizer.useSoundFontCache
            ? SoundFontConverterModel.cacheRoot.path
            : ""
        bridgeConfig.useSoundFontForSpc =
            optimizer.useSoundFontForSpc
        bridgeConfig.soundFontMelodicSampleRate =
            optimizer.soundFontMelodicSampleRate
        bridgeConfig.soundFontPercussionSampleRate =
            optimizer.soundFontPercussionSampleRate
        bridgeConfig.splitIntoParts =
            optimizer.splitIntoParts
        bridgeConfig.splitPartCount =
            optimizer.splitPartCount
        bridgeConfig.splitMode =
            optimizer.splitMode.bridgeValue
        bridgeConfig.splitPartLengthsSeconds =
            optimizer.splitPartLengthsSeconds.map(
                NSNumber.init(value:)
            )
        bridgeConfig.splitPartLengthsBars =
            optimizer.splitPartLengthsBars.map(
                NSNumber.init(value:)
            )
        bridgeConfig.mergedTrackTargets =
            Dictionary(
                uniqueKeysWithValues:
                    optimizer.mergedTrackTargets.map {
                        (String($0.key), NSNumber(value: $0.value))
                    }
            )
        bridgeConfig.drumSampleAssignments =
            Dictionary(
                uniqueKeysWithValues:
                    optimizer.drumSampleAssignments.map {
                        (String($0.key), $0.value)
                    }
            )
        bridgeConfig.disabledTrackEffects =
            Dictionary(
                uniqueKeysWithValues:
                    optimizer.disabledTrackEffects.map {
                        (
                            String($0.key),
                            $0.value.sorted().map(
                                NSNumber.init(value:)
                            )
                        )
                    }
            )
        bridgeConfig.isolatedPartStartTick =
            optimizer.isolatedPartStartTick
        bridgeConfig.isolatedPartEndTick =
            optimizer.isolatedPartEndTick
        bridgeConfig.enableDrumBaking =
            optimizer.enableDrumBaking
        bridgeConfig.drumBakeBudgetBytes =
            UInt(optimizer.drumBakeBudgetBytes)
        bridgeConfig.drumBakeMinHits =
            optimizer.drumBakeMinHits
        bridgeConfig.drumBakeWindowTicks =
            optimizer.drumBakeWindowTicks
        bridgeConfig.drumBakeDbStep =
            optimizer.drumBakeDbStep
        bridgeConfig.drumBakeSampleRate =
            optimizer.drumBakeSampleRate
        bridgeConfig.smartSampleTrim =
            optimizer.smartSampleTrim
        bridgeConfig.smartSampleTrimLevel =
            optimizer.smartSampleTrimLevel
        bridgeConfig.trackSampleRateCaps =
            Dictionary(
                uniqueKeysWithValues:
                    optimizer.trackSampleRateCaps.map {
                        (NSNumber(value: $0.key), NSNumber(value: $0.value))
                    }
            )
        bridgeConfig.drumSampleRateCaps =
            Dictionary(
                uniqueKeysWithValues:
                    optimizer.drumSampleRateCaps.map {
                        (NSNumber(value: $0.key), NSNumber(value: $0.value))
                    }
            )

        return bridgeConfig
    }

    private func beginTask(_ title: String) {
        runningTaskTitles.append(title)
        activeTaskTitle = title
    }

    private func endTask(_ title: String) {
        if let index = runningTaskTitles.lastIndex(of: title) {
            runningTaskTitles.remove(at: index)
        }
        activeTaskTitle = runningTaskTitles.last
    }

    // Stops a running SoundFont conversion and drops the analysis or export
    // task from the status row. Any analysis still running is ignored.
    func cancelActiveTask() {
        if isConvertingSamples {
            SessionLog.shared.log(
                "soundfont",
                "song conversion cancel requested"
            )
            Midi2SpcBridge.cancelSoundFontConversion()
            soundFontConversionStatus =
                "Stopping after the samples in progress…"
        }
        if let activeTaskTitle {
            SessionLog.shared.log(
                "task",
                "cancel requested: \(activeTaskTitle)"
            )
        }
        analysisQueued = false
        analysisRevision += 1
        runningTaskTitles.removeAll()
        activeTaskTitle = nil
    }

    // Fraction of the song's SoundFont rows converted so far, or nil when
    // no conversion is running or no row needs one.
    var conversionFraction: Double? {
        guard isConvertingSamples, let analysis else {
            return nil
        }
        let keys =
            analysis.tracks
                .filter { $0.soundFontSampleCount > 0 }
                .map { "track:\($0.trackIndex)" } +
            analysis.drumKit
                .filter { $0.soundFontSampleCount > 0 }
                .map { "drum:\($0.noteNumber)" }
        guard !keys.isEmpty else {
            return nil
        }
        let total = keys.reduce(0.0) {
            $0 + min(1, max(0, rowProgress[$1] ?? 0))
        }
        return total / Double(keys.count)
    }

    private func runExport(
        title: String,
        destination: String,
        _ work: @escaping () throws -> [URL]
    ) {
        beginTask(title)
        SessionLog.shared.log("export", "start \(destination)")
        Task.detached {
            let outcome: Result<[URL], Error>
            do {
                outcome = .success(try work())
            } catch {
                outcome = .failure(error)
            }
            await MainActor.run {
                self.endTask(title)
                switch outcome {
                case .success(let urls):
                    let bytes = urls.reduce(0) {
                        $0 + (SessionLog.byteCount(atPath: $1.path) ?? 0)
                    }
                    SessionLog.shared.log(
                        "export",
                        "finished \(urls.count) file(s), \(bytes) bytes written to \(destination)"
                    )
                case .failure(let failure):
                    SessionLog.shared.log(
                        "export",
                        "failed for \(destination): \(failure.localizedDescription)"
                    )
                    self.alertMessage =
                        failure.localizedDescription
                }
            }
        }
    }

    /// Resets sample assignments whose file is gone to automatic. Otherwise one missing file fails every
    /// analysis, including of other MIDI files, until the app is restarted.
    private func dropMissingSampleAssignments() {
        let fileManager = FileManager.default
        var missing: [String] = []
        for (track, path) in optimizer.trackSampleAssignments
            where path.hasPrefix("/") && !fileManager.fileExists(atPath: path) {
            optimizer.trackSampleAssignments.removeValue(forKey: track)
            missing.append("track \(track)")
        }
        for (note, path) in optimizer.drumSampleAssignments
            where path.hasPrefix("/") && !fileManager.fileExists(atPath: path) {
            optimizer.drumSampleAssignments.removeValue(forKey: note)
            missing.append("drum \(note)")
        }
        guard !missing.isEmpty else { return }
        SessionLog.shared.log("analysis", "reset missing sample assignments: \(missing.joined(separator: ", "))")
        alertMessage = "A sample file for \(missing.joined(separator: ", ")) was missing, so it was reset to automatic."
    }

    func refreshAnalysis() {
        logOptionChanges()
        guard let loadedMidiURL else {
            return
        }
        guard !analysisInFlight else {
            analysisQueued = true
            return
        }
        analysisInFlight = true
        analysisQueued = false
        beginTask("Analyzing…")

        dropMissingSampleAssignments()
        let bridgeConfig = makeBridgeConfig()

        previewPcm = nil
        originalPreviewPcm = nil
        compactedPreviewPcm = nil
        analysisRevision += 1
        let requestedRevision = analysisRevision
        let path = loadedMidiURL.path
        let startedAt = ProcessInfo.processInfo.systemUptime
        Task.detached {
            let outcome: Result<Midi2SpcAnalysis, Error>
            do {
                outcome = .success(
                    try Midi2SpcBridge
                        .analyzeMIDI(
                            atPath: path,
                            optimizerConfig:
                                bridgeConfig
                        )
                )
            } catch {
                outcome = .failure(error)
            }
            let seconds =
                ProcessInfo.processInfo.systemUptime - startedAt
            await MainActor.run {
                self.analysisInFlight = false
                self.endTask("Analyzing…")
                if self.analysisQueued {
                    self.refreshAnalysis()
                    return
                }
                guard
                    requestedRevision ==
                        self.analysisRevision
                else {
                    return
                }
                switch outcome {
                case .success(let result):
                    self.analysis = result
                    self.refreshSoundFontCatalog()
                    self.logAnalysis(
                        result,
                        seconds: seconds
                    )
                case .failure(let error):
                    self.analysis = nil
                    SessionLog.shared.log(
                        "analysis",
                        "failed after \(String(format: "%.2f", seconds)) s: \(error.localizedDescription)"
                    )
                    self.alertMessage =
                        error.localizedDescription
                }
            }
        }
    }

    private func logAnalysis(
        _ result: Midi2SpcAnalysis,
        seconds: Double
    ) {
        let log = SessionLog.shared
        let aram = result.aramUsage
        log.log(
            "analysis",
            String(
                format: "finished in %.2f s: duration %.1f s, tempo %.1f BPM, tracks %ld, notes %ld, max voices %ld (compacted peak %ld), avg density %.2f",
                seconds,
                result.durationSeconds,
                result.tempoBPM,
                result.trackCount,
                result.noteCount,
                result.maxSimultaneousNotes,
                result.compactedPeakPolyphony,
                result.averageVoiceDensity
            )
        )
        log.log(
            "analysis",
            "ARAM used \(aram.used) / capacity \(aram.capacity) bytes, overflow \(aram.overflow): driver \(aram.driverBytes), echo \(aram.echoBytes), directory \(aram.directoryBytes), sequence \(aram.sequenceBytes), BRR pool \(aram.brrPoolBytes)"
        )
        for reason in result.blockerReasons {
            log.log("analysis", "blocker: \(reason)")
        }
        for warning in result.validationWarnings {
            log.log("analysis", "warning: \(warning)")
        }
        if !result.soundFontPath.isEmpty,
           result.soundFontPath != loggedSoundFontPath {
            loggedSoundFontPath = result.soundFontPath
            log.log(
                "soundfont",
                "loaded \(result.soundFontPath) (\(SessionLog.sizeText(atPath: result.soundFontPath))), \(result.soundFontPresetCount) presets, name \(result.soundFontName)"
            )
        }
    }

    func convertSongSoundFontSamples() {
        guard analysis != nil,
              let loadedMidiURL,
              !optimizer.soundFontPath.isEmpty,
              !isConvertingSamples else {
            return
        }
        isConvertingSamples = true
        rowProgress = [:]
        soundFontConversionStatus = "Converting…"
        beginTask("Converting SoundFont samples…")
        SessionLog.shared.log(
            "soundfont",
            "song conversion start: \(loadedMidiURL.path) with \(optimizer.soundFontPath), cache \(optimizer.useSoundFontCache ? SoundFontConverterModel.cacheRoot.path : "off")"
        )

        let bridgeConfig = makeBridgeConfig()
        let path = loadedMidiURL.path
        let root = SoundFontConverterModel.cacheRoot.path
        let state = self
        Task.detached {
            let outcome: Result<
                Midi2SpcSoundFontSongConversionResult,
                Error
            >
            do {
                let result = try Midi2SpcBridge
                    .convertSongSoundFontSamples(
                        forPath: path,
                        optimizerConfig: bridgeConfig,
                        cacheRoot: root,
                        rowProgress: { key, fraction in
                            Task { @MainActor in
                                state.rowProgress[key] = fraction
                            }
                        }
                    )
                outcome = .success(result)
            } catch {
                outcome = .failure(error)
            }
            await MainActor.run {
                state.finishSongConversion(outcome)
            }
        }
    }

    private func finishSongConversion(
        _ outcome: Result<
            Midi2SpcSoundFontSongConversionResult,
            Error
        >
    ) {
        isConvertingSamples = false
        rowProgress = [:]
        endTask("Converting SoundFont samples…")
        switch outcome {
        case .success(let result):
            SessionLog.shared.log(
                "soundfont",
                "song conversion \(result.cancelled ? "cancelled" : "finished"): converted \(result.entriesConverted) rows, \(result.entriesAlreadyCached) already cached, \(result.bytesWritten) bytes written, \(String(format: "%.2f", result.seconds)) s"
            )
            soundFontConversionStatus = result.cancelled
                ? "Stopped"
                : String(
                    format: "Converted %ld samples, %ld already cached, %.1f KB, %.1f s",
                    result.entriesConverted,
                    result.entriesAlreadyCached,
                    Double(result.bytesWritten) / 1024,
                    result.seconds
                )
        case .failure(let error):
            SessionLog.shared.log(
                "soundfont",
                "song conversion failed: \(error.localizedDescription)"
            )
            soundFontConversionStatus =
                "Conversion failed: \(error.localizedDescription)"
        }
        refreshAnalysis()
    }

    func scheduleLiveRefresh() {
        selectedPreset = .custom
        analysisRevision += 1
        liveRefreshTask?.cancel()
        liveRefreshTask = Task {
            try? await Task.sleep(
                nanoseconds: 40_000_000
            )
            guard !Task.isCancelled else {
                return
            }
            refreshAnalysis()
        }
    }

    func loadSoundFont() {
        let panel = NSOpenPanel()
        panel.allowsMultipleSelection = false
        panel.canChooseDirectories = false
        panel.canChooseFiles = true
        panel.allowedContentTypes = [
            UTType(filenameExtension: "sf2")!,
            UTType(filenameExtension: "sf3")!
        ]
        NSApp.activate(ignoringOtherApps: true)
        guard panel.runModal() == .OK,
              let url = panel.url else {
            return
        }
        optimizer.soundFontPath = url.path
        SessionLog.shared.log(
            "soundfont",
            "selected \(url.path) (\(SessionLog.sizeText(atPath: url.path)))"
        )
        UserDefaults.standard.set(
            url.path,
            forKey: "Midi2Spc.soundFontPath"
        )
        configurationDidChange()
    }

    func configurationDidChange() {
        selectedPreset = .custom
        refreshSoundFontCatalog()
        refreshAnalysis()
    }

    private static let trackOptionKeys: Set<String> = [
        "disabledTrackIndices",
        "trackSampleAssignments",
        "trackOctaveOffsets",
        "trackSampleRateCaps",
        "drumTrackOverrides",
        "disabledTrackEffects",
        "mergedTrackTargets"
    ]

    private static let drumOptionKeys: Set<String> = [
        "mutedDrumNotes",
        "drumSampleAssignments",
        "drumOctaveOffsets",
        "drumSampleRateCaps"
    ]

    private func optionSnapshot() -> [String: Any] {
        guard let data = try? JSONEncoder().encode(optimizer.document()),
              let object =
                (try? JSONSerialization.jsonObject(with: data))
                as? [String: Any] else {
            return [:]
        }
        return object
    }

    private func optionText(_ value: Any?) -> String {
        guard let value else {
            return "unset"
        }
        if let text = value as? String {
            return text.isEmpty ? "(empty)" : text
        }
        guard let data = try? JSONSerialization.data(
                withJSONObject: value,
                options: [.fragmentsAllowed, .sortedKeys]
              ),
              let text = String(data: data, encoding: .utf8) else {
            return "\(value)"
        }
        return text
    }

    // Names a track or drum entry in the option log, e.g. "track #3 Bass".
    private func optionLabel(_ key: String, _ entry: String) -> String {
        guard let index = Int(entry) else {
            return entry
        }
        if Self.trackOptionKeys.contains(key) {
            let name = analysis?.tracks.first(where: {
                $0.trackIndex == index
            })?.name
            return name.map { "track #\(index) \($0)" } ?? "track #\(index)"
        }
        if Self.drumOptionKeys.contains(key) {
            let name = analysis?.drumKit.first(where: {
                $0.noteNumber == index
            })?.name
            return name.map { "drum #\(index) \($0)" } ?? "drum #\(index)"
        }
        return entry
    }

    // Logs every config value that changed since the previous call, as
    // "option <key>: <old> -> <new>". Collection entries are logged one by one.
    private func logOptionChanges() {
        let current = optionSnapshot()
        let previous = loggedOptions
        loggedOptions = current
        let log = SessionLog.shared
        for key in Set(current.keys).union(previous.keys).sorted() {
            let oldValue = previous[key]
            let newValue = current[key]
            if oldValue is [String: Any] || newValue is [String: Any] {
                let oldDict = oldValue as? [String: Any] ?? [:]
                let newDict = newValue as? [String: Any] ?? [:]
                let entries = Set(oldDict.keys)
                    .union(newDict.keys)
                    .sorted {
                        (Int($0) ?? Int.max, $0) <
                            (Int($1) ?? Int.max, $1)
                    }
                for entry in entries {
                    let before = optionText(oldDict[entry])
                    let after = optionText(newDict[entry])
                    if before != after {
                        log.log(
                            "option",
                            "\(key)[\(optionLabel(key, entry))]: \(before) -> \(after)"
                        )
                    }
                }
            } else if oldValue is [Any] || newValue is [Any] {
                let oldItems = (oldValue as? [Any] ?? []).map {
                    optionText($0)
                }
                let newItems = (newValue as? [Any] ?? []).map {
                    optionText($0)
                }
                for item in newItems where !oldItems.contains(item) {
                    log.log(
                        "option",
                        "\(key)[\(optionLabel(key, item))]: added"
                    )
                }
                for item in oldItems where !newItems.contains(item) {
                    log.log(
                        "option",
                        "\(key)[\(optionLabel(key, item))]: removed"
                    )
                }
            } else {
                let before = optionText(oldValue)
                let after = optionText(newValue)
                if before != after {
                    log.log(
                        "option",
                        "\(key): \(before) -> \(after)"
                    )
                }
            }
        }
    }

    func disableAllOptimizations() {
        stopPreview()
        optimizer.stage1Enabled = false
        optimizer.preserveTiming = true
        optimizer.quantizeEnabled = false
        optimizer.stage2Enabled = false
        optimizer.optimizeVoices = false
        optimizer.removeEmptyTracks = false
        optimizer.enableSampleMerging = false
        optimizer.allowPitchShiftedChordReuse =
            false
        optimizer.enableSmartVoiceStealing = true
        optimizer.dropInnerChordTonesFirst =
            false
        optimizer.useAllAvailableVoices = false
        optimizer.enableDynamicVoiceAllocation =
            true
        optimizer.extractHardwareEcho = false
        optimizer.detectEchoChannels = false
        optimizer.enableHocketChannelPacking =
            false
        optimizer.useUniversalPlaceholderBrr =
            false
        optimizer.enableSampleCountReduction =
            false
        optimizer.shareSamplesAcrossSimilarGmPrograms =
            false
        optimizer.disableChordBakingWhenSampleLimited =
            false
        optimizer.enableSequenceCompression =
            false
        optimizer.extractSubroutines = false
        optimizer.enableTransposedSubroutines =
            false
        optimizer.thinContinuousControllers =
            false
        optimizer.useSoundFontForSpc = false
        optimizer.autoAssignBundledSamples =
            false
        optimizer.proceduralFallback = false
        optimizer.enableDrumBaking = false
        optimizer.trackOctaveOffsets.removeAll()
        optimizer.drumOctaveOffsets.removeAll()
        optimizer.trackSampleRateCaps.removeAll()
        optimizer.drumSampleRateCaps.removeAll()
        optimizer.smartSampleTrim = false
        optimizer.smartSampleTrimLevel = 0
        selectedPreset = .custom
        previewPcm = nil
        compactedPreviewPcm = nil
        SessionLog.shared.log("action", "Disable All Optimizations")
        refreshAnalysis()
    }

    func resetAllSettings() {
        SessionLog.shared.log("action", "Reset All Settings")
        stopPreview()
        liveRefreshTask?.cancel()
        liveRefreshTask = nil
        analysisRevision += 1
        previewLoadRevision += 1
        isPreviewLoading = false
        previewEngine.reset()
        loadedMidiURL = nil
        optimizer = OptimizerConfig()
        logOptionChanges()
        analysis = nil
        diagnosticsVisible = true
        isDropTargeted = false
        alertMessage = nil
        selectedPreset = .custom
        selectedSampleTracks.removeAll()
        selectedDrumNotes.removeAll()
        previewMonitorMode = .compacted
        playingTrackIndex = nil
        playingSplitPartIndex = nil
        previewPcm = nil
        originalPreviewPcm = nil
        compactedPreviewPcm = nil
        previewOffsetFrames = 0
        previewStartedAt = 0
        UserDefaults.standard.removeObject(
            forKey: "Midi2Spc.soundFontPath"
        )
        Midi2SpcBridge.resetEngineState()
    }

    func toggleAutomaticSamples(
        _ enabled: Bool
    ) {
        optimizer.autoAssignBundledSamples =
            enabled
        configurationDidChange()
    }

    func setProceduralFallback(
        _ enabled: Bool
    ) {
        optimizer.proceduralFallback = enabled
        configurationDidChange()
    }


    func setAllTracksSelected(_ selected: Bool) {
        if selected,
           let tracks = analysis?.tracks {
            selectedSampleTracks =
                Set(tracks.map {
                    Int($0.trackIndex)
                })
        } else {
            selectedSampleTracks.removeAll()
        }
    }

    func setAllDrumsSelected(_ selected: Bool) {
        if selected,
           let pieces = analysis?.drumKit {
            selectedDrumNotes =
                Set(pieces.map {
                    Int($0.noteNumber)
                })
        } else {
            selectedDrumNotes.removeAll()
        }
    }

    private func playAuditionPcm(
        _ pcm: Data,
        label: String
    ) {
        stopPreview()
        do {
            schedulePcm(pcm, fromFrame: 0)
            try previewEngine.start()
            previewPlayer.play()
            SessionLog.shared.log("preview", "start \(label)")
        } catch {
            stopPreview()
            alertMessage =
                error.localizedDescription
        }
    }

    // Renders a one-note audition off the main thread and plays it through
    // the preview engine.
    private func auditionRendered(
        _ label: String,
        render: @escaping (Midi2SpcAnalysis) throws -> Data
    ) {
        guard let analysis else {
            return
        }
        stopPreview()
        previewLoadRevision += 1
        let revision = previewLoadRevision
        isPreviewLoading = true
        Task.detached {
            do {
                let pcm = try render(analysis)
                await MainActor.run {
                    guard revision ==
                            self.previewLoadRevision else {
                        return
                    }
                    self.isPreviewLoading =
                        false
                    self.playAuditionPcm(
                        pcm,
                        label: label
                    )
                }
            } catch {
                await MainActor.run {
                    guard revision ==
                            self.previewLoadRevision else {
                        return
                    }
                    self.isPreviewLoading =
                        false
                    SessionLog.shared.log(
                        "preview",
                        "audition \(label) failed: \(error.localizedDescription)"
                    )
                    self.alertMessage =
                        error.localizedDescription
                }
            }
        }
    }

    func auditionMidiNote(
        trackIndex: Int,
        midiNote: Int
    ) {
        auditionRendered(
            "\(formatName) track #\(trackIndex) note \(midiNote)"
        ) { analysis in
            try Midi2SpcBridge
                .renderMidiNotePreview(
                    from: analysis,
                    trackIndex: trackIndex,
                    midiNote: midiNote
                )
        }
    }

    func auditionBrrNote(
        samplePath: String,
        midiNote: Int,
        percussion: Bool,
        octaveOffset: Int = 0
    ) {
        auditionRendered(
            "BRR \(URL(fileURLWithPath: samplePath).lastPathComponent) note \(midiNote) octave \(octaveOffset)"
        ) { analysis in
            try Midi2SpcBridge
                .renderBrrNotePreview(
                    from: analysis,
                    samplePath: samplePath,
                    midiNote: midiNote,
                    percussion: percussion,
                    octaveOffset: octaveOffset
                )
        }
    }

    // True when a row's SPC sample comes from the SoundFont, so its BRR
    // preview plays the SoundFont note instead of an assigned BRR file.
    func usesSoundFontSample(_ sampleCount: Int) -> Bool {
        optimizer.useSoundFontForSpc && sampleCount > 0
    }

    // Plays one note of a row's SoundFont sample. rowKey is "track:<index>"
    // or "drum:<midiNote>".
    func auditionSoundFontRow(
        rowKey: String,
        midiNote: Int
    ) {
        auditionRendered(
            "SoundFont \(rowKey) note \(midiNote)"
        ) { analysis in
            guard let pcm =
                    Midi2SpcBridge
                        .renderSoundFontRowNotePreview(
                            from: analysis,
                            rowKey: rowKey,
                            midiNote: midiNote
                        ) else {
                throw NSError(
                    domain: "Midi2SpcPreview",
                    code: 3,
                    userInfo: [
                        NSLocalizedDescriptionKey:
                            "Unable to render the SoundFont preview for \(rowKey)."
                    ]
                )
            }
            return pcm
        }
    }

    func setTrackEnabled(_ enabled: Bool, index: Int) {
        if optimizer.removeEmptyTracks,
           let track = analysis?.tracks.first(where: {
               $0.trackIndex == index
           }),
           track.noteCount == 0 {
            optimizer.disabledTrackIndices.insert(index)
            refreshAnalysis()
            return
        }
        if enabled {
            optimizer.disabledTrackIndices.remove(index)
        } else {
            optimizer.disabledTrackIndices.insert(index)
        }
        refreshAnalysis()
    }

    func setDrumNoteEnabled(
        _ enabled: Bool,
        note: Int
    ) {
        if enabled {
            optimizer.mutedDrumNotes.remove(note)
        } else {
            optimizer.mutedDrumNotes.insert(note)
        }
        configurationDidChange()
    }

    func setTrackEffectEnabled(
        _ enabled: Bool,
        trackIndex: Int,
        effectId: Int
    ) {
        var effects =
            optimizer.disabledTrackEffects[
                trackIndex
            ] ?? []
        if enabled {
            effects.remove(effectId)
        } else {
            effects.insert(effectId)
        }
        optimizer.disabledTrackEffects[
            trackIndex
        ] = effects
        configurationDidChange()
    }

    func selectSample(
        _ relativePath: String?,
        forTrack trackIndex: Int
    ) {
        if let relativePath {
            optimizer.trackSampleAssignments[
                trackIndex
            ] = relativePath
        } else {
            optimizer.trackSampleAssignments.removeValue(
                forKey: trackIndex
            )
        }
        configurationDidChange()
    }

    func setTrackOctaveOffset(
        _ offset: Int,
        trackIndex: Int
    ) {
        let clamped =
            min(4, max(-4, offset))
        if clamped == 0 {
            optimizer.trackOctaveOffsets
                .removeValue(
                    forKey: trackIndex
                )
        } else {
            optimizer.trackOctaveOffsets[
                trackIndex
            ] = clamped
        }
        configurationDidChange()
    }

    func setDrumOctaveOffset(
        _ offset: Int,
        note: Int
    ) {
        let clamped =
            min(4, max(-4, offset))
        if clamped == 0 {
            optimizer.drumOctaveOffsets
                .removeValue(forKey: note)
        } else {
            optimizer.drumOctaveOffsets[
                note
            ] = clamped
        }
        configurationDidChange()
    }

    func assignSampleToSelectedTracks(
        _ relativePath: String?
    ) {
        SessionLog.shared.log(
            "multi-track",
            "assign sample \(relativePath ?? "Automatic") to tracks \(selectedSampleTracks.sorted())"
        )
        for trackIndex in selectedSampleTracks {
            if let relativePath {
                optimizer.trackSampleAssignments[
                    trackIndex
                ] = relativePath
            } else {
                optimizer.trackSampleAssignments.removeValue(
                    forKey: trackIndex
                )
            }
        }
        configurationDidChange()
    }

    func setTrackSampleRateCap(
        _ hz: Int?,
        trackIndex: Int
    ) {
        optimizer.trackSampleRateCaps[trackIndex] = hz
        configurationDidChange()
    }

    func setDrumSampleRateCap(
        _ hz: Int?,
        note: Int
    ) {
        optimizer.drumSampleRateCaps[note] = hz
        configurationDidChange()
    }

    func selectDrumSample(
        _ relativePath: String?,
        note: Int
    ) {
        if let relativePath {
            optimizer.drumSampleAssignments[
                note
            ] = relativePath
        } else {
            optimizer.drumSampleAssignments
                .removeValue(forKey: note)
        }
        configurationDidChange()
    }

    func setSampleRateCapForSelectedTracks(_ hz: Int?) {
        SessionLog.shared.log(
            "multi-track",
            "sample rate \(sampleRateCapTitle(hz)) for tracks \(selectedSampleTracks.sorted())"
        )
        for trackIndex in selectedSampleTracks {
            optimizer.trackSampleRateCaps[trackIndex] = hz
        }
        configurationDidChange()
    }

    func setSampleRateCapForSelectedDrums(_ hz: Int?) {
        SessionLog.shared.log(
            "multi-percussion",
            "sample rate \(sampleRateCapTitle(hz)) for drum notes \(selectedDrumNotes.sorted())"
        )
        for note in selectedDrumNotes {
            optimizer.drumSampleRateCaps[note] = hz
        }
        configurationDidChange()
    }

    func assignDrumSampleToSelected(
        _ relativePath: String?
    ) {
        SessionLog.shared.log(
            "multi-percussion",
            "assign sample \(relativePath ?? "Automatic") to drum notes \(selectedDrumNotes.sorted())"
        )
        for note in selectedDrumNotes {
            if let relativePath {
                optimizer.drumSampleAssignments[
                    note
                ] = relativePath
            } else {
                optimizer.drumSampleAssignments
                    .removeValue(forKey: note)
            }
        }
        configurationDidChange()
    }

    /// Rows of the same kind whose explicit assignment is the same sample, excluding the row itself.
    func pairedTracks(with trackIndex: Int) -> [Int] {
        pairedRows(in: optimizer.trackSampleAssignments, key: trackIndex)
    }

    func pairedDrums(with note: Int) -> [Int] {
        pairedRows(in: optimizer.drumSampleAssignments, key: note)
    }

    private func pairedRows(
        in assignments: [Int: String],
        key: Int
    ) -> [Int] {
        guard let path = assignments[key] else {
            return []
        }
        let identity = sampleIdentity(path)
        return assignments
            .filter {
                $0.key != key &&
                sampleIdentity($0.value) == identity
            }
            .map(\.key)
            .sorted()
    }

    /// The sample a row plays, as a path other rows can take: its explicit assignment, else its automatic SoundFont sample.
    func effectiveSamplePath(
        explicit: String?,
        automaticSampleIndex: Int
    ) -> String? {
        if let explicit, !explicit.isEmpty {
            return explicit
        }
        return automaticSampleIndex >= 0
            ? soundFontSamplePath(index: automaticSampleIndex, cents: 0)
            : nil
    }

    func assignSameSampleToSelectedTracks(fromTrack source: Int) {
        guard let analysis,
              let row = analysis.tracks.first(where: {
                  Int($0.trackIndex) == source
              }),
              let path = effectiveSamplePath(
                  explicit: optimizer.trackSampleAssignments[source],
                  automaticSampleIndex: Int(row.soundFontSampleIndex)
              ) else {
            return
        }
        let targets = analysis.tracks
            .filter {
                selectedSampleTracks.contains(Int($0.trackIndex)) &&
                $0.canAssignTrackSample
            }
            .map { Int($0.trackIndex) }
        SessionLog.shared.log(
            "multi-track",
            "assign same sample \(path) to tracks \(targets.sorted())"
        )
        for track in targets {
            optimizer.trackSampleAssignments[track] = path
        }
        configurationDidChange()
    }

    func assignSameSampleToSelectedDrums(fromNote source: Int) {
        guard let analysis,
              let piece = analysis.drumKit.first(where: {
                  Int($0.noteNumber) == source
              }),
              let path = effectiveSamplePath(
                  explicit: optimizer.drumSampleAssignments[source],
                  automaticSampleIndex: Int(piece.soundFontSampleIndex)
              ) else {
            return
        }
        SessionLog.shared.log(
            "multi-percussion",
            "assign same sample \(path) to drum notes \(selectedDrumNotes.sorted())"
        )
        for note in selectedDrumNotes {
            optimizer.drumSampleAssignments[note] = path
        }
        configurationDidChange()
    }

    /// Gives the selected drum rows one SoundFont sample. Each row is pitch-shifted to the pitch its own sample has.
    func autoAssignDrumFamily() {
        guard let analysis else {
            return
        }
        var members: [(note: Int, sampleIndex: Int)] = []
        for note in selectedDrumNotes.sorted() {
            guard let piece = analysis.drumKit.first(where: {
                      Int($0.noteNumber) == note
                  }),
                  let path = effectiveSamplePath(
                      explicit: optimizer.drumSampleAssignments[note],
                      automaticSampleIndex: Int(piece.soundFontSampleIndex)
                  ),
                  let index = soundFontSampleIndex(fromPath: path) else {
                continue
            }
            members.append((note: note, sampleIndex: index))
        }
        guard members.count >= 2 else {
            SessionLog.shared.log(
                "multi-percussion",
                "auto family needs two SoundFont drum samples, found \(members.count)"
            )
            return
        }
        let fontPath = optimizer.soundFontPath
        SessionLog.shared.log(
            "multi-percussion",
            "auto family for drum notes \(members.map(\.note))"
        )
        Task.detached {
            var measured: [(note: Int, sampleIndex: Int, hz: Double)] = []
            for member in members {
                guard let info = Midi2SpcBridge.soundFontSampleInfo(
                    forPath: fontPath,
                    sampleIndex: member.sampleIndex
                ) else {
                    continue
                }
                // Unpitched samples fall back to their root key in equal temperament.
                let rootKey = (info["rootKey"] as? NSNumber)?.intValue ?? 69
                let hz =
                    Midi2SpcBridge.soundFontSampleFrequencyHz(
                        forPath: fontPath,
                        sampleIndex: member.sampleIndex
                    )?.doubleValue
                    ?? 440 * pow(2, Double(rootKey - 69) / 12)
                measured.append((
                    note: member.note,
                    sampleIndex: member.sampleIndex,
                    hz: hz
                ))
            }
            await MainActor.run {
                self.applyDrumFamily(measured)
            }
        }
    }

    private func applyDrumFamily(
        _ rows: [(note: Int, sampleIndex: Int, hz: Double)]
    ) {
        guard rows.count >= 2 else {
            return
        }
        // The median pitch keeps the largest shift as small as the family allows.
        let source = rows.sorted { $0.hz < $1.hz }[rows.count / 2]
        for row in rows {
            let cents = Int((1200 * log2(row.hz / source.hz)).rounded())
            optimizer.drumSampleAssignments[row.note] =
                soundFontSamplePath(
                    index: source.sampleIndex,
                    cents: cents
                )
            SessionLog.shared.log(
                "multi-percussion",
                "drum note \(row.note) uses SoundFont sample \(source.sampleIndex) shifted \(cents) cents"
            )
        }
        configurationDidChange()
    }

    /// Display name for an explicit assignment path.
    func assignedSampleTitle(_ path: String) -> String {
        if let procedural = ProceduralSynthCatalog.title(forPath: path) {
            return procedural
        }
        if let index = soundFontSampleIndex(fromPath: path) {
            let name = soundFontSampleNameByIndex[index] ?? "Sample \(index)"
            let cents = soundFontShiftCents(fromPath: path)
            let shift = cents == 0 ? "" : " (\(cents > 0 ? "+" : "")\(cents)¢)"
            return "SoundFont · \(name)\(shift)"
        }
        return ((path as NSString)
            .deletingPathExtension as NSString)
            .lastPathComponent
    }

    /// Loads the SoundFont's preset and sample catalog once per font path.
    func refreshSoundFontCatalog() {
        let path = optimizer.soundFontPath
        guard path != soundFontCatalogPath else {
            return
        }
        soundFontCatalogPath = path
        soundFontCatalog = []
        soundFontSampleNameByIndex = [:]
        guard !path.isEmpty else {
            return
        }
        Task.detached {
            let raw = (try? Midi2SpcBridge.soundFontPresetCatalog(forPath: path)) as? [[String: Any]] ?? []
            let presets = soundFontPresetOptions(from: raw)
            await MainActor.run {
                guard self.soundFontCatalogPath == path else {
                    return
                }
                self.soundFontCatalog = presets
                var names: [Int: String] = [:]
                for preset in presets {
                    for sample in preset.samples where names[sample.index] == nil {
                        names[sample.index] = sample.name
                    }
                }
                self.soundFontSampleNameByIndex = names
            }
        }
    }

    func mergeSelectedTracks() {
        guard analysis != nil,
              selectedSampleTracks.count > 1 else {
            return
        }
        let indices =
            selectedSampleTracks.sorted()
        let warnings =
            Midi2SpcBridge.mergeWarnings(
                for: analysis!,
                trackIndices:
                    indices.map(NSNumber.init(value:))
            )
        if !warnings.isEmpty {
            let alert = NSAlert()
            alert.messageText =
                "Merge selected \(formatName) tracks?"
            alert.informativeText =
                "Merging may lose or reinterpret the following data:\n\n" +
                warnings.map { "• \($0)" }
                    .joined(separator: "\n") +
                "\n\nAre you sure?"
            alert.alertStyle = .warning
            alert.addButton(withTitle: "OK")
            alert.addButton(withTitle: "Cancel")
            guard alert.runModal() ==
                    .alertFirstButtonReturn else {
                SessionLog.shared.log(
                    "multi-track",
                    "merge cancelled at warning dialog"
                )
                return
            }
        }
        SessionLog.shared.log(
            "multi-track",
            "merge tracks \(indices) into track #\(indices[0])" +
            (warnings.isEmpty ? "" : " after warnings: \(warnings.joined(separator: "; "))")
        )
        let target = indices[0]
        for source in indices.dropFirst() {
            optimizer.mergedTrackTargets[
                source
            ] = target
        }
        selectedSampleTracks = [target]
        configurationDidChange()
    }

    func overrideTrackDrum(
        _ override: Bool?,
        index: Int
    ) {
        if let override {
            optimizer.drumTrackOverrides[index] = override
        } else {
            optimizer.drumTrackOverrides.removeValue(
                forKey: index
            )
        }
        configurationDidChange()
    }

    func selectPreset(_ preset: OptimizerPreset) {
        selectedPreset = preset
        guard preset != .custom else {
            return
        }
        SessionLog.shared.log("preset", "applied \(preset.rawValue)")

        resetDrumBakingDefaults()
        switch preset {
        case .timFollin:
            optimizer.voicePriorityMode = .melodyHighest
            optimizer.enableSampleMerging = true
            optimizer.allowPitchShiftedChordReuse = true
            optimizer.chordTickTolerance = 18
            optimizer.minChordOccurrences = 2
            optimizer.enableSmartVoiceStealing = true
            optimizer.dropInnerChordTonesFirst = true
            optimizer.sustainTailTruncationThreshold = 8
            optimizer.extractHardwareEcho = true
            optimizer.maxEchoDelay = 10
            optimizer.enableHocketChannelPacking = true
            optimizer.minHocketGapMs = 8
            optimizer.useUniversalPlaceholderBrr = false
            optimizer.enableSampleCountReduction = false
        case .squareRpg:
            optimizer.voicePriorityMode = .bassLowest
            optimizer.enableSampleMerging = true
            optimizer.allowPitchShiftedChordReuse = true
            optimizer.chordTickTolerance = 10
            optimizer.minChordOccurrences = 3
            optimizer.enableSmartVoiceStealing = true
            optimizer.dropInnerChordTonesFirst = false
            optimizer.sustainTailTruncationThreshold = 6
            optimizer.extractHardwareEcho = true
            optimizer.maxEchoDelay = 8
            optimizer.enableHocketChannelPacking = true
            optimizer.minHocketGapMs = 15
            optimizer.useUniversalPlaceholderBrr = false
            optimizer.enableSampleCountReduction = false
        case .safe:
            optimizer.voicePriorityMode = .perTrackWeight
            optimizer.enableSampleMerging = false
            optimizer.allowPitchShiftedChordReuse = false
            optimizer.chordTickTolerance = 0
            optimizer.minChordOccurrences = 8
            optimizer.enableSmartVoiceStealing = false
            optimizer.dropInnerChordTonesFirst = true
            optimizer.sustainTailTruncationThreshold = 4
            optimizer.extractHardwareEcho = false
            optimizer.maxEchoDelay = 0
            optimizer.enableHocketChannelPacking = true
            optimizer.minHocketGapMs = 25
            optimizer.useUniversalPlaceholderBrr = true
            optimizer.enableSampleCountReduction = true
            optimizer.maxAllowedSamples = 32
            optimizer.shareSamplesAcrossSimilarGmPrograms = true
            optimizer.disableChordBakingWhenSampleLimited = true
        case .custom:
            break
        }
        refreshAnalysis()
    }

    private func resetDrumBakingDefaults() {
        optimizer.enableDrumBaking = false
        optimizer.drumBakeBudgetBytes = 16_384
        optimizer.drumBakeMinHits = 5
        optimizer.drumBakeWindowTicks = 15
        optimizer.drumBakeDbStep = 2.5
        optimizer.drumBakeSampleRate = 16_000
    }

    func saveConfigJSON() {
        let panel = NSSavePanel()
        panel.allowedContentTypes = [.json]
        panel.nameFieldStringValue = "Midi2SpcConfig.json"
        NSApp.activate(ignoringOtherApps: true)
        guard panel.runModal() == .OK, let url = panel.url else {
            return
        }

        do {
            let encoder = JSONEncoder()
            encoder.outputFormatting = [.prettyPrinted, .sortedKeys]
            try encoder.encode(optimizer.document()).write(
                to: url,
                options: .atomic
            )
            SessionLog.shared.log(
                "config",
                "saved \(url.path)"
            )
        } catch {
            alertMessage = "Unable to save config: \(error.localizedDescription)"
        }
    }

    func loadConfigJSON() {
        let panel = NSOpenPanel()
        panel.allowedFileTypes = ["json"]
        panel.allowsMultipleSelection = false
        NSApp.activate(ignoringOtherApps: true)
        guard panel.runModal() == .OK, let url = panel.url else {
            return
        }

        do {
            let data = try Data(contentsOf: url)
            let document =
                try JSONDecoder().decode(
                    OptimizerConfigDocument.self,
                    from: data
                )
            optimizer.apply(document)
            selectedPreset = .custom
            SessionLog.shared.log(
                "config",
                "loaded \(url.path)"
            )
            refreshAnalysis()
        } catch {
            alertMessage = "Unable to load config: \(error.localizedDescription)"
        }
    }

    func exportAudio(
        source: AudioExportSource,
        format: AudioExportFormat
    ) {
        guard let analysis else {
            alertMessage = "Open a \(songNoun) before exporting audio."
            return
        }
        if format == .mp3, !Midi2SpcBridge.mp3EncoderAvailable() {
            alertMessage =
                "MP3 export needs the LAME encoder. Install it with: brew install lame"
            return
        }
        let ext = format.rawValue
        let base = URL(fileURLWithPath: analysis.sourcePath)
            .deletingPathExtension()
            .lastPathComponent

        NSApp.activate(ignoringOtherApps: true)
        var targets: [(AudioExportSource, URL)] = []
        if source == .both {
            let panel = NSOpenPanel()
            panel.canChooseFiles = false
            panel.canChooseDirectories = true
            panel.canCreateDirectories = true
            panel.prompt = "Export Here"
            panel.message =
                "Choose the folder for the original and SPC files."
            guard panel.runModal() == .OK, let folder = panel.url else {
                return
            }
            targets = [
                (.original, folder.appendingPathComponent("\(base) (original).\(ext)")),
                (.spc, folder.appendingPathComponent("\(base) (SPC).\(ext)")),
            ]
        } else {
            let panel = NSSavePanel()
            panel.allowedContentTypes = [UTType(filenameExtension: ext)!]
            panel.nameFieldStringValue =
                "\(base) (\(source == .original ? "original" : "SPC")).\(ext)"
            guard panel.runModal() == .OK, let url = panel.url else {
                return
            }
            targets = [(source, url)]
        }

        let isTracker = loadedSongIsTracker
        runExport(
            title: "Exporting audio…",
            destination: targets.map { $0.1.path }.joined(separator: ", ")
        ) {
            var written: [URL] = []
            for (kind, url) in targets {
                let pcm: Data
                switch kind {
                case .original:
                    if isTracker {
                        pcm = try Midi2SpcBridge.renderOriginalTracker(from: analysis)
                    } else {
                        pcm = try Midi2SpcBridge.renderOriginalPreview(
                            from: analysis,
                            trackIndex: nil
                        )
                    }
                case .spc, .both:
                    pcm = try Midi2SpcBridge.renderPreview(from: analysis)
                }
                try Midi2SpcBridge.writeAudio(to: url, pcm: pcm, format: ext)
                written.append(url)
            }
            return written
        }
    }

    func exportSPC() {
        guard let analysis else {
            alertMessage = "Open a \(songNoun) before exporting SPC data."
            return
        }
        if optimizer.splitIntoParts,
           !analysis.splitParts.isEmpty,
           analysis.splitParts.allSatisfy(\.canExportSpc) {
            exportSplitSPCs()
            return
        }
        guard analysis.canExportSpc else {
            alertMessage =
                analysis.blockerReasons.count > 0
                    ? analysis.blockerReasons
                        .map { $0 as String }
                        .joined(separator: "\n")
                    : "Adjust tracks and optimizer settings before exporting."
            return
        }

        let panel = NSSavePanel()
        panel.allowedContentTypes = [UTType(filenameExtension: "spc")!]
        panel.nameFieldStringValue =
            URL(fileURLWithPath: analysis.sourcePath)
                .deletingPathExtension()
                .lastPathComponent + ".spc"

        NSApp.activate(ignoringOtherApps: true)
        guard panel.runModal() == .OK, let url = panel.url else {
            return
        }

        runExport(
            title: "Exporting SPC…",
            destination: url.path
        ) {
            try Midi2SpcBridge.exportSPC(to: url, from: analysis)
            return [url]
        }
    }

    func exportSplitSPCs() {
        guard let analysis,
              !analysis.splitParts.isEmpty else {
            alertMessage = "No sequence split parts are available."
            return
        }
        let panel = NSOpenPanel()
        panel.canChooseDirectories = true
        panel.canChooseFiles = false
        panel.canCreateDirectories = true
        panel.prompt = "Export Parts"
        NSApp.activate(ignoringOtherApps: true)
        guard panel.runModal() == .OK,
              let url = panel.url else {
            return
        }
        runExport(
            title: "Exporting SPC…",
            destination: url.path
        ) {
            try Midi2SpcBridge
                .exportSplitSPCs(
                    toDirectory: url,
                    from: analysis
                )
        }
    }

    func isolateSplitPart(
        _ part: Midi2SpcSplitPart
    ) {
        guard let loadedMidiURL else {
            return
        }
        let isolatedState =
            AppState(
                initialMidiURL:
                    loadedMidiURL,
                initialConfig:
                    optimizer.document(),
                isolatedStartTick:
                    Int(part.startTick),
                isolatedEndTick:
                    Int(part.endTick)
            )
        let window = NSWindow(
            contentRect:
                NSRect(
                    x: 0,
                    y: 0,
                    width: 1_280,
                    height: 780
                ),
            styleMask: [
                .titled,
                .closable,
                .miniaturizable,
                .resizable
            ],
            backing: .buffered,
            defer: false
        )
        window.isReleasedWhenClosed = true
        window.title =
            "Midi2Spc — Part \(part.partIndex)"
        window.contentViewController =
            NSHostingController(
                rootView:
                    ProjectWindowView(
                        initialState:
                            isolatedState
                    )
            )
        window.center()
        window.makeKeyAndOrderFront(nil)
    }

    func toggleDiagnostics() {
        diagnosticsVisible.toggle()
    }

    func togglePreview() {
        if isPreviewPlaying,
           playingTrackIndex == nil {
            stopPreview()
            return
        }
        startPreview(trackIndex: nil)
    }

    func toggleTrackPreview(_ trackIndex: Int) {
        if isPreviewPlaying,
           playingTrackIndex == trackIndex {
            stopPreview()
            return
        }
        startPreview(trackIndex: trackIndex)
    }

    /// The loaded song's format for labels: MIDI, or the module's extension (XM, IT, S3M, MOD).
    var formatName: String {
        guard loadedSongIsTracker,
              let format = loadedMidiURL?.pathExtension.uppercased() else {
            return "MIDI"
        }
        return format
    }

    /// What the loaded file is called in messages.
    var songNoun: String {
        guard loadedMidiURL != nil else {
            return "MIDI file or module"
        }
        return loadedSongIsTracker ? "\(formatName) module" : "MIDI file"
    }

    /// The Monitor label. A tracker module's original is played by libxmp, so it is named for the format.
    func monitorTitle(for mode: PreviewMonitorMode) -> String {
        guard mode == .original, loadedSongIsTracker,
              let format = loadedMidiURL?.pathExtension.uppercased() else {
            return mode.rawValue
        }
        return "A: Original \(format)"
    }

    /// The stored sample rates of the current conversion, for the Sample Downsampling box.
    var sampleRateInUseText: String {
        guard let rates = analysis?.storedSampleRates, !rates.isEmpty else {
            return "Sample rate in use: analyze a module to see it."
        }
        var counts: [Int: Int] = [:]
        for rate in rates {
            counts[rate.intValue, default: 0] += 1
        }
        let parts = counts.keys.sorted().map { hz -> String in
            let count = counts[hz] ?? 0
            return "\(hz) Hz (\(count) \(count == 1 ? "sample" : "samples"))"
        }
        return "Sample rate in use: " + parts.joined(separator: ", ")
    }

    /// Bit n set mutes S-DSP voice n in the SPC preview.
    var mutedVoiceMask: Int {
        mutedVoices.reduce(0) { $0 | (1 << $1) }
    }

    /// Mutes or unmutes one S-DSP voice. The change reaches the running SPC monitor without restarting it.
    func toggleVoiceMute(_ voice: Int) {
        guard (0..<8).contains(voice),
              previewMonitorMode == .compacted else {
            return
        }
        if mutedVoices.contains(voice) {
            mutedVoices.remove(voice)
        } else {
            mutedVoices.insert(voice)
        }
        livePlayback?.setMutedVoices(mutedVoiceMask)
    }

    func setMonitorMode(
        _ mode: PreviewMonitorMode
    ) {
        guard mode != previewMonitorMode else {
            return
        }
        let position = currentPreviewFrame()
        let wasPlaying =
            isPreviewPlaying &&
            playingTrackIndex == nil
        stopPreview()
        previewMonitorMode = mode
        if wasPlaying {
            startPreview(
                trackIndex: nil,
                fromFrame: position
            )
        }
    }

    private func startPreview(
        trackIndex: Int?,
        fromFrame: Int? = nil
    ) {
        guard let analysis else {
            alertMessage = "Open and analyze a \(songNoun) before previewing."
            return
        }

        stopPreview()
        previewLoadRevision += 1
        if trackIndex == nil && previewMonitorMode == .compacted {
            startLivePreview(
                analysis: analysis,
                revision: previewLoadRevision,
                fromFrame: fromFrame
            )
            return
        }
        let requestRevision =
            previewLoadRevision
        // Full-song playback begins at the S-DSP start cursor unless a position is given.
        let startFrame =
            fromFrame
            ?? (trackIndex == nil
                ? Int(min(max(0, playbackStartSeconds), analysis.durationSeconds) * 32_000)
                : 0)
        let monitorMode =
            previewMonitorMode
        let isTracker = loadedSongIsTracker
        let mutedMask = mutedVoiceMask
        let cachedPcm =
            trackIndex == nil
            ? (monitorMode == .original
                ? originalPreviewPcm
                : compactedPreviewPcm)
            : nil
        isPreviewLoading = true
        SessionLog.shared.log(
            "preview",
            "start requested, mode \(trackIndex.map { "track #\($0) (\(PreviewMonitorMode.original.rawValue))" } ?? monitorMode.rawValue)"
        )
        Task.detached {
            do {
                let pcm: Data
                if let cachedPcm {
                    pcm = cachedPcm
                } else if let trackIndex {
                    pcm =
                        try Midi2SpcBridge
                            .renderOriginalPreview(
                                from: analysis,
                                trackIndex:
                                    NSNumber(
                                        value:
                                            trackIndex
                                    )
                            )
                } else if monitorMode ==
                    .original {
                    if isTracker {
                        pcm = try Midi2SpcBridge
                            .renderOriginalTracker(
                                from: analysis
                            )
                    } else {
                        pcm = try Midi2SpcBridge
                            .renderOriginalPreview(
                                from: analysis,
                                trackIndex: nil
                            )
                    }
                } else {
                    pcm =
                        try Midi2SpcBridge
                            .renderPreview(
                                from: analysis,
                                mutedVoices: mutedMask
                            )
                }
                await MainActor.run {
                    guard
                        requestRevision ==
                            self.previewLoadRevision
                    else {
                        return
                    }
                    self.isPreviewLoading =
                        false
                    self.previewPcm = pcm
                    if trackIndex == nil {
                        if monitorMode ==
                            .original {
                            self.originalPreviewPcm =
                                pcm
                        } else {
                            self.compactedPreviewPcm =
                                pcm
                        }
                    }
                    do {
                        self.schedulePcm(
                            pcm,
                            fromFrame:
                                startFrame
                        )
                        self.playingTrackIndex =
                            trackIndex
                        self
                            .playingSplitPartIndex =
                            nil
                        try self.previewEngine
                            .start()
                        self.previewPlayer.play()
                    } catch {
                        self.stopPreview()
                        self.alertMessage =
                            error
                                .localizedDescription
                    }
                }
            } catch {
                await MainActor.run {
                    guard
                        requestRevision ==
                            self.previewLoadRevision
                    else {
                        return
                    }
                    self.isPreviewLoading =
                        false
                    self.alertMessage =
                        error.localizedDescription
                }
            }
        }
    }

    /// Plays the SPC monitor live. Voice mutes reach the running emulator, so the song keeps playing through them.
    private func startLivePreview(
        analysis: Midi2SpcAnalysis,
        revision: Int,
        fromFrame: Int?
    ) {
        let startFrame =
            fromFrame
            ?? Int(min(max(0, playbackStartSeconds), analysis.durationSeconds) * 32_000)
        let cachedProgram =
            liveProgramSource === analysis ? liveProgram : nil
        let mask = mutedVoiceMask
        isPreviewLoading = true
        SessionLog.shared.log("preview", "start requested, mode \(PreviewMonitorMode.compacted.rawValue) (live)")
        Task.detached {
            do {
                let program =
                    try cachedProgram
                    ?? Midi2SpcBridge.prepareLivePreview(from: analysis)
                guard let playback = Midi2SpcLivePlayback(
                    program: program,
                    startFrame: startFrame,
                    mutedVoices: mask
                ) else {
                    throw NSError(
                        domain: "Midi2SpcPreview",
                        code: 4,
                        userInfo: [
                            NSLocalizedDescriptionKey:
                                "Unable to start the SPC preview."
                        ]
                    )
                }
                // Fills the ring before the audio engine starts, so playback begins without an underrun.
                playback.start()
                await MainActor.run {
                    guard revision == self.previewLoadRevision else {
                        playback.stop()
                        return
                    }
                    self.isPreviewLoading = false
                    self.liveProgram = program
                    self.liveProgramSource = analysis
                    self.playingTrackIndex = nil
                    self.playingSplitPartIndex = nil
                    self.livePlayback = playback
                    do {
                        try self.attachLiveSource(playback)
                        self.isPreviewPlaying = true
                        self.startLiveTimer()
                    } catch {
                        self.stopPreview()
                        self.alertMessage = error.localizedDescription
                    }
                }
            } catch {
                await MainActor.run {
                    guard revision == self.previewLoadRevision else {
                        return
                    }
                    self.isPreviewLoading = false
                    self.alertMessage = error.localizedDescription
                }
            }
        }
    }

    private func attachLiveSource(
        _ playback: Midi2SpcLivePlayback
    ) throws {
        guard
            let format = AVAudioFormat(
                commonFormat: .pcmFormatFloat32,
                sampleRate: 32_000,
                channels: 2,
                interleaved: false
            )
        else {
            throw NSError(
                domain: "Midi2SpcPreview",
                code: 3,
                userInfo: [
                    NSLocalizedDescriptionKey:
                        "Unable to create the preview audio format."
                ]
            )
        }
        if let previous = liveSourceNode {
            previewEngine.detach(previous)
        }
        previewPlayer.stop()
        let node = AVAudioSourceNode(format: format) { _, _, frameCount, audioBufferList in
            let buffers = UnsafeMutableAudioBufferListPointer(audioBufferList)
            guard buffers.count >= 2,
                  let left = buffers[0].mData?.assumingMemoryBound(to: Float.self),
                  let right = buffers[1].mData?.assumingMemoryBound(to: Float.self)
            else {
                return noErr
            }
            playback.renderLeft(left, right: right, frames: Int(frameCount))
            return noErr
        }
        previewEngine.attach(node)
        previewEngine.connect(
            node,
            to: previewEngine.mainMixerNode,
            format: format
        )
        liveSourceNode = node
        if !previewEngine.isRunning {
            try previewEngine.start()
        }
    }

    /// Stops the live playback when the song has played through.
    private func startLiveTimer() {
        liveTimer?.invalidate()
        liveTimer = Timer.scheduledTimer(
            withTimeInterval: 0.25,
            repeats: true
        ) { [weak self] _ in
            Task { @MainActor in
                guard let self,
                      let playback = self.livePlayback,
                      playback.finished else {
                    return
                }
                self.stopPreview()
            }
        }
    }

    private func schedulePcm(
        _ pcm: Data,
        fromFrame offset: Int
    ) {
        let totalFrames =
            pcm.count / MemoryLayout<Int16>.size / 2
        previewOffsetFrames =
            min(max(0, offset), totalFrames)
        guard previewOffsetFrames < totalFrames else {
            stopPreview()
            return
        }
        do {
            guard
                let format = AVAudioFormat(
                    commonFormat: .pcmFormatFloat32,
                    sampleRate: 32_000,
                    channels: 2,
                    interleaved: false
                )
            else {
                throw NSError(
                    domain: "Midi2SpcPreview",
                    code: 1,
                    userInfo: [
                        NSLocalizedDescriptionKey:
                            "Unable to create the preview audio format."
                    ]
                )
            }

            let samplePairs =
                totalFrames - previewOffsetFrames
            guard
                let buffer = AVAudioPCMBuffer(
                    pcmFormat: format,
                    frameCapacity: AVAudioFrameCount(samplePairs)
                ),
                let left = buffer.floatChannelData?[0],
                let right = buffer.floatChannelData?[1]
            else {
                throw NSError(
                    domain: "Midi2SpcPreview",
                    code: 2,
                    userInfo: [
                        NSLocalizedDescriptionKey:
                            "Unable to allocate the preview buffer."
                    ]
                )
            }

            buffer.frameLength = AVAudioFrameCount(samplePairs)
            pcm.withUnsafeBytes { raw in
                let samples = raw.bindMemory(to: Int16.self)
                for frame in 0..<samplePairs {
                    let source =
                        (previewOffsetFrames + frame) * 2
                    left[frame] =
                        Float(samples[source]) / 32_768.0
                    right[frame] =
                        Float(samples[source + 1]) /
                        32_768.0
                }
            }

            previewPlayer.stop()
            previewEngine.disconnectNodeOutput(previewPlayer)
            previewEngine.connect(
                previewPlayer,
                to: previewEngine.mainMixerNode,
                format: format
            )
            isPreviewPlaying = true
            previewStartedAt =
                ProcessInfo.processInfo.systemUptime
            previewPlayer.scheduleBuffer(buffer) {
                Task { @MainActor in
                    self.stopPreview()
                }
            }
        } catch {
            stopPreview()
            alertMessage = error.localizedDescription
        }
    }

    private func currentPreviewFrame() -> Int {
        guard isPreviewPlaying else {
            return 0
        }
        if let livePlayback {
            return livePlayback.positionFrames
        }
        let elapsed =
            ProcessInfo.processInfo.systemUptime -
            previewStartedAt
        return previewOffsetFrames +
            Int(max(0, elapsed) * 32_000)
    }

    /// Song position of full-song playback in seconds, or nil when no full-song playback runs.
    func previewPlayheadSeconds() -> Double? {
        guard isPreviewPlaying,
              playingSplitPartIndex == nil else {
            return nil
        }
        return Double(currentPreviewFrame()) / 32_000
    }

    /// Moves the start cursor used by the next full-song playback. Ignored while playing.
    func setPlaybackStartSeconds(_ seconds: Double) {
        guard !isPreviewPlaying,
              !isPreviewLoading,
              let analysis else {
            return
        }
        playbackStartSeconds =
            min(max(0, seconds), analysis.durationSeconds)
    }

    func toggleSplitPartPreview(
        _ partIndex: Int
    ) {
        if isPreviewPlaying &&
           playingSplitPartIndex == partIndex {
            stopPreview()
            return
        }
        guard let analysis else {
            return
        }
        stopPreview()
        previewLoadRevision += 1
        let requestRevision =
            previewLoadRevision
        isPreviewLoading = true
        SessionLog.shared.log(
            "preview",
            "start requested, mode split part \(partIndex)"
        )
        Task.detached {
            do {
                let pcm =
                    try Midi2SpcBridge
                        .renderSplitPreview(
                            from: analysis,
                            part: partIndex
                        )
                await MainActor.run {
                    guard
                        requestRevision ==
                            self.previewLoadRevision
                    else {
                        return
                    }
                    self.isPreviewLoading =
                        false
                    self.previewPcm = pcm
                    do {
                        self.schedulePcm(
                            pcm,
                            fromFrame: 0
                        )
                        self.playingTrackIndex =
                            nil
                        self
                            .playingSplitPartIndex =
                            partIndex
                        try self.previewEngine
                            .start()
                        self.previewPlayer.play()
                    } catch {
                        self.stopPreview()
                        self.alertMessage =
                            error
                                .localizedDescription
                    }
                }
            } catch {
                await MainActor.run {
                    guard
                        requestRevision ==
                            self.previewLoadRevision
                    else {
                        return
                    }
                    self.isPreviewLoading =
                        false
                    self.alertMessage =
                        error.localizedDescription
                }
            }
        }
    }

    func stopPreview() {
        if isPreviewPlaying || isPreviewLoading {
            SessionLog.shared.log("preview", "stop")
        }
        previewLoadRevision += 1
        isPreviewLoading = false
        liveTimer?.invalidate()
        liveTimer = nil
        if let node = liveSourceNode {
            previewEngine.detach(node)
            liveSourceNode = nil
        }
        livePlayback?.stop()
        livePlayback = nil
        previewPlayer.stop()
        if previewEngine.isRunning {
            previewEngine.stop()
        }
        isPreviewPlaying = false
        playingTrackIndex = nil
        playingSplitPartIndex = nil
    }
}

struct MetricCard: View {
    let title: String
    let value: String

    var body: some View {
        VStack(alignment: .leading, spacing: 6) {
            Text(title)
                .font(.caption)
                .foregroundStyle(.secondary)
            Text(value)
                .font(.title3.monospacedDigit())
        }
        .frame(maxWidth: .infinity, alignment: .leading)
        .padding(12)
        .background(.quaternary, in: RoundedRectangle(cornerRadius: 8))
    }
}

struct AramUsageView: View {
    let usage: Midi2SpcAramUsage

    private var segments: [(String, Int, Color)] {
        [
            ("Driver", usage.driverBytes, .blue),
            ("Echo", usage.echoBytes, .cyan),
            ("Directory", usage.directoryBytes, .yellow),
            ("Sequence", usage.sequenceBytes, .orange),
            ("BRR Pool", usage.brrPoolBytes, .purple)
        ]
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                Text("ARAM Usage")
                    .font(.headline)
                Spacer()
                Text("\(usage.used) / 65,536 bytes")
                    .font(.caption.monospacedDigit())
                    .foregroundStyle(.secondary)
            }

            GeometryReader { geometry in
                ZStack(alignment: .leading) {
                    RoundedRectangle(cornerRadius: 6)
                        .fill(.quaternary)

                    HStack(spacing: 1) {
                        ForEach(Array(segments.enumerated()), id: \.offset) {
                            _, segment in
                            let width =
                                geometry.size.width *
                                CGFloat(segment.1) /
                                CGFloat(max(usage.capacity, 1))
                            Rectangle()
                                .fill(segment.2)
                                .frame(width: max(width, segment.1 > 0 ? 1 : 0))
                        }
                    }
                    .clipShape(RoundedRectangle(cornerRadius: 6))
                }
            }
            .frame(height: 18)

            ProgressView(
                value: Double(usage.used),
                total: Double(usage.capacity)
            )

            HStack(spacing: 12) {
                ForEach(Array(segments.enumerated()), id: \.offset) {
                    _, segment in
                    HStack(spacing: 5) {
                        Circle()
                            .fill(segment.2)
                            .frame(width: 7, height: 7)
                        Text("\(segment.0): \(segment.1)")
                            .font(.caption2)
                    }
                }
            }

            HStack {
                Text("Remaining: \(usage.remaining)")
                Spacer()
                Text(usage.overflow > 0
                     ? "Overflow: \(usage.overflow)"
                     : "Within 64 KB")
                    .foregroundStyle(usage.overflow > 0 ? .red : .green)
            }
            .font(.caption)
        }
    }
}

/// Maps song ticks to seconds with the tempo map, the same arithmetic as sourceTickSeconds in the bridge.
struct SongTimeline {
    let ppq: Int
    let durationTicks: Int
    private let tempos: [(tick: Int, bpm: Double)]
    private let signatures: [(tick: Int, numerator: Int, denominator: Int)]

    init(analysis: Midi2SpcAnalysis) {
        ppq = max(1, analysis.ticksPerQuarterNote)
        durationTicks = max(1, analysis.durationTicks)
        tempos = analysis.tempoMap.map {
            (tick: Int($0.tick), bpm: $0.bpm)
        }
        signatures = analysis.timeSignatureMap.map {
            (
                tick: Int($0.tick),
                numerator: Int($0.numerator),
                denominator: Int($0.denominator)
            )
        }
    }

    func seconds(atTick tick: Int) -> Double {
        var seconds = 0.0
        var previousTick = 0
        var bpm = 120.0
        for tempo in tempos {
            let end = min(tick, tempo.tick)
            if end > previousTick {
                seconds += Double(end - previousTick) * 60 / (bpm * Double(ppq))
                previousTick = end
            }
            if tempo.tick > tick {
                break
            }
            if tempo.bpm > 0 {
                bpm = tempo.bpm
            }
        }
        if tick > previousTick {
            seconds += Double(tick - previousTick) * 60 / (bpm * Double(ppq))
        }
        return seconds
    }

    /// The first tick at or after the given time. Seconds are monotonic in ticks, so this searches.
    func tick(atSeconds target: Double) -> Int {
        var low = 0
        var high = durationTicks
        while low < high {
            let middle = (low + high) / 2
            if seconds(atTick: middle) < target {
                low = middle + 1
            } else {
                high = middle
            }
        }
        return low
    }

    /// Bar start ticks with bar numbers, following the time-signature map.
    func bars() -> [(tick: Int, number: Int)] {
        var result: [(tick: Int, number: Int)] = []
        var tick = 0
        var numerator = 4
        var denominator = 4
        var signatureIndex = 0
        while tick < durationTicks && result.count < 10_000 {
            while signatureIndex < signatures.count,
                  signatures[signatureIndex].tick <= tick {
                numerator = max(1, signatures[signatureIndex].numerator)
                denominator = max(1, signatures[signatureIndex].denominator)
                signatureIndex += 1
            }
            result.append((tick: tick, number: result.count + 1))
            tick += max(1, ppq * 4 * numerator / denominator)
        }
        return result
    }
}

/// Bar numbers above the S-DSP timelines. Labels thin out as bars get narrower.
private struct BarRuler: View {
    let bars: [(tick: Int, number: Int)]
    let durationTicks: Int

    var body: some View {
        Canvas { context, size in
            let total = CGFloat(max(1, durationTicks))
            context.fill(
                Path(CGRect(origin: .zero, size: size)),
                with: .color(Color.secondary.opacity(0.08))
            )
            let barWidth =
                bars.count > 1
                ? size.width * CGFloat(bars[1].tick) / total
                : size.width
            var labelEvery = 1
            while CGFloat(labelEvery) * barWidth < 30,
                  labelEvery < 512 {
                labelEvery *= 2
            }
            for (index, bar) in bars.enumerated() {
                let x = size.width * CGFloat(bar.tick) / total
                var line = Path()
                if index % labelEvery == 0 {
                    line.move(to: CGPoint(x: x, y: 0))
                    line.addLine(to: CGPoint(x: x, y: size.height))
                    context.draw(
                        Text("\(bar.number)")
                            .font(.system(size: 8, design: .monospaced))
                            .foregroundColor(.secondary),
                        at: CGPoint(x: x + 2, y: 1),
                        anchor: .topLeading
                    )
                } else {
                    line.move(to: CGPoint(x: x, y: size.height - 5))
                    line.addLine(to: CGPoint(x: x, y: size.height))
                }
                context.stroke(
                    line,
                    with: .color(Color.secondary.opacity(0.5)),
                    lineWidth: 1
                )
            }
        }
    }
}

struct ChannelActivityView: View {
    @EnvironmentObject var appState: AppState
    let analysis: Midi2SpcAnalysis
    @Binding var selectedChannel: Int?

    // The channel label column plus its gap. Every timeline starts at this x.
    private let timelineInset: CGFloat = 84
    private let muteWidth: CGFloat = 30
    private let labelWidth: CGFloat = 38
    private let rulerHeight: CGFloat = 18
    private let rowHeight: CGFloat = 22
    private let rowSpacing: CGFloat = 3

    private var blockHeight: CGFloat {
        rulerHeight + rowSpacing + 8 * rowHeight + 7 * rowSpacing
    }

    private var eventsByChannel: [[Midi2SpcChannelEvent]] {
        var channels =
            Array(repeating: [Midi2SpcChannelEvent](), count: 8)
        for event in analysis.channelEvents {
            if (0..<8).contains(Int(event.channel)) {
                channels[Int(event.channel)].append(event)
            }
        }
        return channels
    }

    private var isPlaying: Bool {
        appState.previewPlayheadSeconds() != nil
    }

    private var positionLabel: String {
        if let seconds = appState.previewPlayheadSeconds() {
            return "Playing \(clockText(seconds))"
        }
        return "Start \(clockText(appState.playbackStartSeconds)) · click the timeline to move it"
    }

    private func clockText(_ seconds: Double) -> String {
        let whole = max(0, seconds)
        let minutes = Int(whole) / 60
        let remainder = whole - Double(minutes * 60)
        return String(format: "%d:%05.2f", minutes, remainder)
    }

    var body: some View {
        let timeline = SongTimeline(analysis: analysis)
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Text("8-Channel S-DSP Activity")
                    .font(.headline)
                Spacer()
                Text(positionLabel)
                    .font(.caption.monospacedDigit())
                    .foregroundStyle(.secondary)
                Button {
                    if isPlaying {
                        appState.stopPreview()
                    } else {
                        appState.togglePreview()
                    }
                } label: {
                    Label(
                        isPlaying ? "Stop" : "Play",
                        systemImage: isPlaying ? "stop.fill" : "play.fill"
                    )
                }
                .disabled(appState.isPreviewLoading)
            }

            TimelineView(
                .animation(
                    minimumInterval: 1.0 / 30,
                    paused: !appState.isPreviewPlaying
                )
            ) { _ in
                timelineBlock(timeline)
            }
        }
        .padding()
        .background(.background, in: RoundedRectangle(cornerRadius: 10))
        .overlay(
            RoundedRectangle(cornerRadius: 10)
                .stroke(.quaternary)
        )
    }

    private func timelineBlock(
        _ timeline: SongTimeline
    ) -> some View {
        let bars = timeline.bars()
        let events = eventsByChannel
        return GeometryReader { geometry in
            let timelineWidth =
                max(1, geometry.size.width - timelineInset)
            let playing = appState.previewPlayheadSeconds()
            let cursorTick = timeline.tick(
                atSeconds: playing ?? appState.playbackStartSeconds
            )
            let playheadX =
                timelineInset +
                timelineWidth * CGFloat(cursorTick) /
                CGFloat(timeline.durationTicks)
            ZStack(alignment: .topLeading) {
                VStack(alignment: .leading, spacing: rowSpacing) {
                    HStack(spacing: 0) {
                        Color.clear
                            .frame(
                                width: timelineInset,
                                height: rulerHeight
                            )
                        BarRuler(
                            bars: bars,
                            durationTicks: timeline.durationTicks
                        )
                        .frame(height: rulerHeight)
                    }
                    ForEach(0..<8, id: \.self) { channel in
                        HStack(spacing: 8) {
                            Button {
                                appState.toggleVoiceMute(channel)
                            } label: {
                                let muted = appState.mutedVoices.contains(channel)
                                Text(muted ? "OFF" : "ON")
                                    .font(
                                        .system(
                                            .caption2,
                                            design: .monospaced
                                        )
                                        .weight(.semibold)
                                    )
                                    .foregroundStyle(
                                        muted ? Color.secondary : Color.primary
                                    )
                                    .frame(
                                        width: muteWidth,
                                        height: rowHeight
                                    )
                                    .background(
                                        muted
                                            ? Color.secondary.opacity(0.18)
                                            : Color.accentColor.opacity(0.22),
                                        in: RoundedRectangle(cornerRadius: 4)
                                    )
                            }
                            .buttonStyle(.plain)
                            .disabled(appState.previewMonitorMode == .original)
                            .help(
                                appState.previewMonitorMode == .original
                                    ? "Muting applies to the SPC monitor"
                                    : appState.mutedVoices.contains(channel)
                                    ? "Unmute S-DSP voice \(channel)"
                                    : "Mute S-DSP voice \(channel) in the SPC preview"
                            )
                            Button {
                                selectedChannel = channel
                            } label: {
                                Text("CH \(channel)")
                                    .font(
                                        .system(
                                            .caption2,
                                            design: .monospaced
                                        )
                                    )
                                    .frame(
                                        width: labelWidth,
                                        alignment: .trailing
                                    )
                            }
                            .buttonStyle(.plain)
                            .help("Inspect channel \(channel)")
                            ChannelTimeline(
                                events: events[channel],
                                durationTicks: timeline.durationTicks,
                                height: rowHeight
                            )
                            .opacity(
                                appState.mutedVoices.contains(channel) ? 0.35 : 1
                            )
                        }
                        .background(
                            selectedChannel == channel
                                ? Color.accentColor.opacity(0.12)
                                : Color.clear,
                            in: RoundedRectangle(cornerRadius: 4)
                        )
                    }
                }

                Rectangle()
                    .fill(
                        playing == nil
                            ? Color.orange
                            : Color.accentColor
                    )
                    .frame(width: 2, height: blockHeight)
                    .offset(x: playheadX - 1)
                    .allowsHitTesting(false)
            }
            .frame(
                width: geometry.size.width,
                height: blockHeight,
                alignment: .topLeading
            )
            .contentShape(Rectangle())
            .gesture(
                SpatialTapGesture()
                    .onEnded { value in
                        guard appState.previewPlayheadSeconds() == nil else {
                            return
                        }
                        let fraction = min(
                            1,
                            max(
                                0,
                                (value.location.x - timelineInset) /
                                timelineWidth
                            )
                        )
                        appState.setPlaybackStartSeconds(
                            timeline.seconds(
                                atTick: Int(
                                    fraction *
                                    CGFloat(timeline.durationTicks)
                                )
                            )
                        )
                    }
            )
        }
        .frame(height: blockHeight)
    }
}

/// The per-channel note inspector. It scrolls with the rest of the content, under the fixed overview.
struct ChannelInspectorView: View {
    @EnvironmentObject var appState: AppState
    let analysis: Midi2SpcAnalysis
    let channel: Int
    let onClose: () -> Void
    @State private var horizontalZoom = 1.0

    private var events: [Midi2SpcChannelEvent] {
        analysis.channelEvents
            .filter { Int($0.channel) == channel }
            .sorted {
                if $0.startTick != $1.startTick {
                    return $0.startTick < $1.startTick
                }
                return $0.pitch < $1.pitch
            }
    }

    private func eventLabel(
        _ event: Midi2SpcChannelEvent
    ) -> String {
        if event.voiceSteal {
            return "STEAL"
        }
        if event.bakedSampleId >= 0 {
            return "Chord \(event.bakedSampleId)"
        }
        return "SRCN \(event.srcn)"
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Button {
                    onClose()
                } label: {
                    Label(
                        "All 8 Channels",
                        systemImage: "chevron.left"
                    )
                }
                .buttonStyle(.borderless)
                Text("Channel \(channel) Inspector")
                    .font(.headline)
                Spacer()
                Text("Horizontal zoom")
                    .font(.caption)
                Slider(
                    value: $horizontalZoom,
                    in: 1...24,
                    step: 0.5
                )
                .frame(width: 180)
                Text(
                    "\(horizontalZoom, specifier: "%.1f")×"
                )
                .font(.caption.monospacedDigit())
                .frame(width: 34, alignment: .trailing)
            }

            GeometryReader { geometry in
                ScrollView([.horizontal]) {
                    ChannelTimeline(
                        events: events,
                        durationTicks: Int(analysis.durationTicks),
                        height: 240,
                        detailed: true
                    )
                    .frame(
                        width:
                            max(
                                geometry.size.width,
                                geometry.size.width *
                                horizontalZoom
                            )
                    )
                }
            }
            .frame(height: 250)

            ScrollView {
                VStack(alignment: .leading, spacing: 2) {
                    if events.isEmpty {
                        Text("No note activity on this channel.")
                            .foregroundStyle(.secondary)
                    } else {
                        ForEach(
                            Array(events.enumerated()),
                            id: \.offset
                        ) { _, event in
                            HStack(spacing: 10) {
                                Text(
                                    event.voiceSteal
                                        ? "STEAL"
                                        : "\(appState.formatName) \(event.pitch)"
                                )
                                .font(
                                    .system(
                                        .caption,
                                        design: .monospaced
                                    )
                                )
                                .frame(width: 72, alignment: .leading)
                                Text("Track \(event.trackIndex)")
                                    .frame(width: 60, alignment: .leading)
                                Text("Tick \(event.startTick)")
                                Text("Duration \(event.durationTicks)")
                                Spacer()
                                Text(eventLabel(event))
                                    .foregroundStyle(.secondary)
                            }
                            .font(.caption)
                            .padding(.vertical, 3)
                        }
                    }
                }
                .frame(maxWidth: .infinity, alignment: .leading)
            }
            .frame(maxHeight: 180)
        }
        .padding()
        .background(.background, in: RoundedRectangle(cornerRadius: 10))
        .overlay(
            RoundedRectangle(cornerRadius: 10)
                .stroke(.quaternary)
        )
    }
}

private struct ChannelTimeline: View {
    @EnvironmentObject var appState: AppState
    let events: [Midi2SpcChannelEvent]
    let durationTicks: Int
    let height: CGFloat
    var detailed = false

    var body: some View {
        Canvas { context, size in
            let background = Path(
                roundedRect:
                    CGRect(
                        origin: .zero,
                        size: size
                    ),
                cornerRadius: 3
            )
            context.fill(
                background,
                with: .color(
                    Color.secondary.opacity(0.12)
                )
            )
            let total =
                CGFloat(max(1, durationTicks))
            for (
                eventIndex,
                event
            ) in events.enumerated() {
                let start = min(
                    size.width - 1,
                    max(
                        0,
                        size.width *
                        CGFloat(event.startTick) /
                        total
                    )
                )
                if event.voiceSteal {
                    var path = Path()
                    path.move(
                        to:
                            CGPoint(
                                x: start - 3,
                                y: 3
                            )
                    )
                    path.addLine(
                        to:
                            CGPoint(
                                x: start + 3,
                                y: 15
                            )
                    )
                    context.stroke(
                        path,
                        with: .color(.red),
                        lineWidth: 1.5
                    )
                    continue
                }

                let eventWidth = max(
                    1,
                    size.width *
                    CGFloat(
                        max(
                            1,
                            event.durationTicks
                        )
                    ) /
                    total
                )
                let lane =
                    detailed
                    ? eventIndex % 12
                    : 0
                let laneHeight =
                    detailed
                    ? max(
                        15,
                        size.height / 12 - 2
                    )
                    : max(
                        1,
                        size.height - 2
                    )
                let rect =
                    CGRect(
                        x: start,
                        y:
                            detailed
                            ? CGFloat(lane) *
                              (laneHeight + 2)
                            : 1,
                        width:
                            min(
                                eventWidth,
                                size.width -
                                    start
                            ),
                        height: laneHeight
                    )
                context.fill(
                    Path(
                        roundedRect:
                            rect,
                        cornerRadius: 2
                    ),
                    with: .color(
                        event.bakedSampleId >= 0
                            ? .purple
                            : .accentColor
                    )
                )
                if detailed &&
                    eventWidth >= 24 {
                    context.draw(
                        Text(
                            "\(appState.formatName) \(event.pitch) · T\(event.trackIndex) · \(event.srcn)"
                        )
                        .font(
                            .system(
                                size: 7,
                                weight:
                                    .medium
                            )
                        )
                        .foregroundColor(
                            .white
                        ),
                        in:
                            rect.insetBy(
                                dx: 2,
                                dy: 0
                            )
                    )
                } else if
                    eventWidth >= 48 {
                    context.draw(
                        Text(
                            event.bakedSampleId >= 0
                                ? "Chord \(event.bakedSampleId)"
                                : "SRCN \(event.srcn)"
                        )
                        .font(
                            .system(
                                size: 7,
                                weight:
                                    .medium
                            )
                        )
                        .foregroundColor(
                            .white
                        ),
                        in:
                            rect.insetBy(
                                dx: 2,
                                dy: 0
                            )
                    )
                }
            }
        }
        .frame(height: height)
    }
}

struct ValidationBanner: View {
    @EnvironmentObject var appState: AppState
    let analysis: Midi2SpcAnalysis

    var body: some View {
        if !analysis.canExportSpc &&
           !(appState.optimizer.splitIntoParts &&
             !analysis.splitParts.isEmpty &&
             analysis.splitParts
                 .allSatisfy(\.canExportSpc)) {
            HStack {
                Image(systemName: "exclamationmark.triangle.fill")
                Text("SPC export blocked: " + analysis.blockerReasons.map { $0 as String }.joined(separator: " · "))
                    .font(.caption)
                    .lineLimit(1)
            }
            .help(analysis.blockerReasons.map { $0 as String }.joined(separator: "\n"))
            .foregroundStyle(.orange)
            .padding(6)
            .frame(maxWidth: .infinity, alignment: .leading)
            .background(
                Color.orange.opacity(0.12),
                in: RoundedRectangle(cornerRadius: 10)
            )
            .overlay(
                RoundedRectangle(cornerRadius: 10)
                    .stroke(Color.orange.opacity(0.45))
            )
        }
    }
}

// Column widths shared by the MIDI Tracks and Drums inspectors so their
// columns line up.
enum InspectorColumns {
    static let select: CGFloat = 44
    static let enabled: CGFloat = 24
    static let number: CGFloat = 40
    static let name: CGFloat = 190
    static let type: CGFloat = 82
    static let sample: CGFloat = 180
    static let soundFont: CGFloat = 250
    static let midiNote: CGFloat = 70
    static let brrNote: CGFloat = 70
    static let octave: CGFloat = 72
    static let channel: CGFloat = 86
    static let notes: CGFloat = 80
    static let preview: CGFloat = 76
    static let effects: CGFloat = 90
    static let sampleRate: CGFloat = 90
}

private func modifiedSampleTitle(_ path: String, fallback: String) -> String {
    let stem = URL(fileURLWithPath: path).deletingPathExtension().lastPathComponent
    let name = stem.range(of: "-mod-").map { String(stem[..<$0.lowerBound]) }
        ?? (fallback.isEmpty ? "Sample" : fallback)
    return "\(name) (mod.)"
}

// Name of a per-row sample rate cap; nil keeps the native rate.
func sampleRateCapTitle(_ hz: Int?) -> String {
    guard let hz else {
        return "Native"
    }
    return "\(hz / 1_000) kHz"
}

// The sample rate choices shared by the Multi-Track and Multi-Percussion
// menus and the per-row menus.
struct SampleRateCapButtons: View {
    let onSelect: (Int?) -> Void

    var body: some View {
        Button("Native (no change)") {
            onSelect(nil)
        }
        Button("32 kHz") {
            onSelect(32_000)
        }
        Button("22 kHz") {
            onSelect(22_050)
        }
        Button("16 kHz") {
            onSelect(16_000)
        }
        Button("8 kHz") {
            onSelect(8_000)
        }
    }
}

// Compact per-row sample rate cap, shown as the current rate.
struct SampleRateCapMenu: View {
    let hz: Int?
    let onSelect: (Int?) -> Void

    var body: some View {
        Menu {
            SampleRateCapButtons(onSelect: onSelect)
        } label: {
            Text(sampleRateCapTitle(hz))
                .font(.caption.monospacedDigit())
        }
        .help("Sample rate cap for this row's SPC sample")
        .frame(
            width: InspectorColumns.sampleRate,
            alignment: .leading
        )
    }
}

// SoundFont sample summary for one MIDI track or drum piece.
private struct SoundFontSampleView: View {
    let useSoundFont: Bool
    let presetName: String
    let sampleCount: Int
    let sampleBytes: Int
    let cached: Bool
    let waveform: [NSNumber]
    let loops: Bool
    let loopStart: Int
    let loopEnd: Int
    let progress: Double?
    let canEdit: Bool
    let onEdit: () -> Void

    var body: some View {
        if useSoundFont && sampleCount > 0 {
            VStack(alignment: .leading, spacing: 3) {
                Text(
                    presetName.isEmpty
                        ? "SoundFont sample"
                        : presetName
                )
                .font(.caption)
                .lineLimit(1)
                HStack(spacing: 6) {
                    Text(sampleBytes > 0
                         ? "\(String(format: "%.1f", Double(sampleBytes) / 1024)) KB · \(sampleCount) \(sampleCount == 1 ? "sample" : "samples")"
                         : "Assigned sample")
                    .font(.caption2.monospacedDigit())
                    .foregroundStyle(.secondary)
                    .lineLimit(1)
                    Spacer(minLength: 0)
                    Text(cached ? "Cached" : "Not converted")
                        .font(.caption2.bold())
                        .foregroundStyle(
                            cached ? Color.green : Color.secondary
                        )
                        .padding(.horizontal, 5)
                        .padding(.vertical, 1)
                        .background(
                            (cached ? Color.green : Color.secondary)
                                .opacity(0.15),
                            in: Capsule()
                        )
                }
                HStack(spacing: 6) {
                    SoundFontWaveformView(
                        peaks: waveform,
                        loops: loops,
                        loopStart: loopStart,
                        loopEnd: loopEnd
                    )
                    Button {
                        onEdit()
                    } label: {
                        Label(
                            "Edit in BRRPreview",
                            systemImage:
                                "waveform.badge.magnifyingglass"
                        )
                        .font(.caption2)
                    }
                    .buttonStyle(.bordered)
                    .controlSize(.small)
                    .fixedSize()
                    .disabled(!canEdit)
                }
                if let progress {
                    ProgressView(value: progress)
                        .controlSize(.small)
                }
            }
            .frame(
                width: InspectorColumns.soundFont,
                alignment: .leading
            )
        } else {
            Text("—")
                .font(.caption)
                .foregroundStyle(.secondary)
                .frame(
                    width: InspectorColumns.soundFont,
                    alignment: .leading
                )
        }
    }
}

// Frame count is not reported, so loop markers are scaled to the larger of
// the two loop points.
private struct SoundFontWaveformView: View {
    let peaks: [NSNumber]
    let loops: Bool
    let loopStart: Int
    let loopEnd: Int

    var body: some View {
        Canvas { context, size in
            let count = peaks.count
            guard count > 0 else {
                return
            }
            let slot = size.width / CGFloat(count)
            let midY = size.height / 2
            var bars = Path()
            for (index, peak) in peaks.enumerated() {
                let half = max(
                    0.5,
                    CGFloat(peak.doubleValue) * midY
                )
                bars.addRect(
                    CGRect(
                        x: CGFloat(index) * slot,
                        y: midY - half,
                        width: max(0.5, slot * 0.8),
                        height: half * 2
                    )
                )
            }
            context.fill(bars, with: .color(.accentColor))

            if loops {
                let span = CGFloat(
                    max(loopEnd, loopStart, 1)
                )
                var markers = Path()
                for frame in [loopStart, loopEnd] {
                    let x = min(
                        size.width - 0.5,
                        max(0.5, CGFloat(max(0, frame)) / span * size.width)
                    )
                    markers.move(to: CGPoint(x: x, y: 0))
                    markers.addLine(to: CGPoint(x: x, y: size.height))
                }
                context.stroke(
                    markers,
                    with: .color(.orange),
                    lineWidth: 1
                )
            }
        }
        .frame(height: 24)
        .background(
            Color.secondary.opacity(0.08),
            in: RoundedRectangle(cornerRadius: 3)
        )
    }
}

struct TrackInspectorView: View {
    @EnvironmentObject var appState: AppState
    let analysis: Midi2SpcAnalysis
    @State private var isExpanded = true

    // Shown in place of "Automatic" when the track's SoundFont notes play the
    // S-DSP noise generator, which has no BRR sample to name.
    private func hardwareNoiseTitle(
        _ track: Midi2SpcTrackSummary
    ) -> String? {
        guard track.hardwareNoiseNoteCount > 0,
              track.assignedSamplePath.isEmpty else {
            return nil
        }
        if track.hardwareNoiseNoteCount >= track.noteCount {
            return "S-DSP hardware noise"
        }
        return "S-DSP noise on \(track.hardwareNoiseNoteCount) of \(track.noteCount) notes"
    }

    private func sampleName(
        _ relativePath: String?,
        automaticName: String
    ) -> String {
        guard let relativePath else {
            return automaticName.isEmpty
                ? "Automatic"
                : "Auto · \(automaticName)"
        }
        if let procedural = ProceduralSynthCatalog.title(forPath: relativePath) {
            return procedural
        }
        if relativePath.hasPrefix("soundfont:") {
            return appState.assignedSampleTitle(relativePath)
        }
        return ((relativePath as NSString)
            .deletingPathExtension as NSString)
            .lastPathComponent
    }

    // The explicit assignment. Without one, the automatic SoundFont sample is shown when the compile used one.
    private func displayedPath(
        _ track: Midi2SpcTrackSummary
    ) -> String {
        if let explicit = appState.optimizer.trackSampleAssignments[Int(track.trackIndex)],
           !explicit.isEmpty {
            return explicit
        }
        return track.soundFontSampleName.isEmpty ? track.assignedSamplePath : ""
    }

    // Rows that share one sample show its name with an asterisk.
    private func sampleMenuTitle(
        _ track: Midi2SpcTrackSummary
    ) -> String {
        let path = displayedPath(track)
        let title = hardwareNoiseTitle(track) ?? (
            path.hasPrefix("/")
                ? modifiedSampleTitle(
                    path,
                    fallback: track.soundFontPresetName.isEmpty
                        ? track.gmInstrumentName
                        : track.soundFontPresetName
                )
                : sampleName(
                    path.isEmpty ? nil : path,
                    automaticName: track.soundFontSampleName
                )
        )
        return appState.pairedTracks(with: Int(track.trackIndex)).isEmpty
            ? title
            : "\(title) *"
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 8) {
            HStack {
                Button {
                    isExpanded.toggle()
                } label: {
                    Image(
                        systemName:
                            isExpanded
                            ? "chevron.down"
                            : "chevron.right"
                    )
                    .font(.caption.bold())
                }
                .buttonStyle(.plain)
                .help(isExpanded ? "Collapse" : "Expand")
                Text("\(appState.formatName) Tracks Inspector")
                    .font(.headline)
                Button {
                    appState.togglePreview()
                } label: {
                    Label(
                        appState.isPreviewPlaying &&
                        appState.playingTrackIndex == nil
                            ? "Stop Complete \(appState.formatName)"
                            : "Play Complete \(appState.formatName)",
                        systemImage:
                            appState.isPreviewPlaying &&
                            appState.playingTrackIndex == nil
                            ? "stop.fill"
                            : "play.fill"
                    )
                }
                .disabled(analysis.tracks.isEmpty)
                Spacer()
                Text(
                    "\(analysis.tracks.filter(\.enabled).count) / \(analysis.tracks.count) enabled"
                )
                .font(.caption)
                .foregroundStyle(.secondary)
                Button(appState.optimizer.disableMelodicNotes ? "Disabled" : "Disable") {
                    appState.optimizer.disableMelodicNotes.toggle()
                    appState.configurationDidChange()
                }
                .tint(appState.optimizer.disableMelodicNotes ? .red : .accentColor)
                .buttonStyle(.borderedProminent)
            }

            if isExpanded {
            HStack {
                Button {
                let selectable =
                    Set(
                        analysis.tracks.map {
                            Int($0.trackIndex)
                        }
                    )
                appState.setAllTracksSelected(
                    !selectable.subtracting(
                        appState
                            .selectedSampleTracks
                    ).isEmpty
                )
                } label: {
                Label(
                    "Select All / None",
                    systemImage:
                        "checklist"
                )
                }
                Text(
                    appState.selectedSampleTracks.isEmpty
                        ? "Select tracks to share one sample assignment"
                        : "\(appState.selectedSampleTracks.count) tracks selected"
                )
                .font(.caption)
                .foregroundStyle(.secondary)
                Spacer()
                if !appState.selectedSampleTracks.isEmpty {
                    Menu("Multi-Track options") {
                        SamplePickerMenu(
                            samples: analysis.bundledSamples,
                            title: "Assign Sample"
                        ) { path in
                            appState
                                .assignSampleToSelectedTracks(
                                    path
                                )
                        }
                        Menu("Assign Same Sample") {
                            ForEach(
                                analysis.tracks.filter {
                                    appState.selectedSampleTracks
                                        .contains(Int($0.trackIndex)) &&
                                    $0.canAssignTrackSample
                                },
                                id: \.trackIndex
                            ) { track in
                                Button(
                                    "Track #\(track.trackIndex) · \(sampleMenuTitle(track))"
                                ) {
                                    appState.assignSameSampleToSelectedTracks(
                                        fromTrack: Int(track.trackIndex)
                                    )
                                }
                            }
                        }
                        Divider()
                        Menu("Sample Rate") {
                            SampleRateCapButtons { hz in
                                appState
                                    .setSampleRateCapForSelectedTracks(
                                        hz
                                    )
                            }
                        }
                        Divider()
                        Button(
                            "Merge Selected Tracks"
                        ) {
                            appState.mergeSelectedTracks()
                        }
                        .disabled(
                            appState
                                .selectedSampleTracks
                                .count < 2
                        )
                        Divider()
                        Button("Edit Selected in BRRPreview") {
                            appState.sendTracksToBRRPreview(
                                Array(appState.selectedSampleTracks)
                            )
                        }
                    }
                }
            }

            Grid(
                alignment: .leading,
                horizontalSpacing: 10,
                verticalSpacing: 6
            ) {
                GridRow {
                    Text("Select")
                        .frame(width: InspectorColumns.select, alignment: .leading)
                    Text("On")
                        .frame(width: InspectorColumns.enabled, alignment: .leading)
                    Text("#")
                        .frame(width: InspectorColumns.number, alignment: .leading)
                    Text("Track / Instrument")
                        .frame(width: InspectorColumns.name, alignment: .leading)
                    Text("Type")
                        .frame(width: InspectorColumns.type, alignment: .leading)
                    Text("Sample")
                        .frame(width: InspectorColumns.sample, alignment: .leading)
                    Text("SoundFont")
                        .frame(width: InspectorColumns.soundFont, alignment: .leading)
                    Text("Max Rate")
                        .frame(width: InspectorColumns.sampleRate, alignment: .leading)
                    Text("\(appState.formatName) Note")
                        .frame(width: InspectorColumns.midiNote, alignment: .leading)
                    Text("BRR Note")
                        .frame(width: InspectorColumns.brrNote, alignment: .leading)
                    Text("Octave")
                        .frame(width: InspectorColumns.octave, alignment: .leading)
                    Text("Channel")
                        .frame(width: InspectorColumns.channel, alignment: .leading)
                    Text("Notes")
                        .frame(width: InspectorColumns.notes, alignment: .leading)
                    Text("Solo Preview")
                        .frame(width: InspectorColumns.preview, alignment: .leading)
                    Text("Effects")
                        .frame(width: InspectorColumns.effects, alignment: .leading)
                }
                .font(.caption2.bold())
                .foregroundStyle(.secondary)
                .lineLimit(1)

                ForEach(analysis.tracks, id: \.trackIndex) {
                    track in
                    GridRow {
                    Button {
                        let index = Int(track.trackIndex)
                        if appState.selectedSampleTracks
                            .contains(index) {
                            appState.selectedSampleTracks
                                .remove(index)
                        } else {
                            appState.selectedSampleTracks
                                .insert(index)
                        }
                    } label: {
                        Image(
                            systemName:
                                appState.selectedSampleTracks
                                    .contains(
                                        Int(track.trackIndex)
                                    )
                                    ? "checkmark.square.fill"
                                    : "square"
                        )
                    }
                    .buttonStyle(.borderless)
                    .help(
                        "Select this track for Multi-Track options"
                    )
                    .frame(width: InspectorColumns.select, alignment: .leading)

                    Toggle(
                        "",
                        isOn: Binding(
                            get: {
                                track.enabled
                            },
                            set: {
                                appState.setTrackEnabled(
                                    $0,
                                    index: Int(track.trackIndex)
                                )
                            }
                        )
                    )
                    .labelsHidden()
                    .toggleStyle(.checkbox)
                    .disabled(
                        track.mergedIntoTrackIndex >= 0 ||
                        appState.optimizer.removeEmptyTracks &&
                        track.noteCount == 0
                    )
                    .frame(width: InspectorColumns.enabled, alignment: .leading)

                    Text("#\(track.trackIndex)")
                        .font(.system(.caption, design: .monospaced))
                        .frame(width: InspectorColumns.number, alignment: .leading)
                    VStack(alignment: .leading, spacing: 2) {
                        Text(track.name)
                            .lineLimit(1)
                        if track.noteCount == 0 &&
                           appState.optimizer.removeEmptyTracks {
                            Text("Empty track · removed from compilation")
                                .font(.caption2)
                                .foregroundStyle(.secondary)
                        } else if track
                            .mergedIntoTrackIndex >= 0 {
                            Text(
                                "Merged into track #\(track.mergedIntoTrackIndex)"
                            )
                            .font(.caption2)
                            .foregroundStyle(.blue)
                        } else {
                            Text(track.gmInstrumentName)
                                .font(.caption2)
                                .foregroundStyle(.secondary)
                        }
                        if track.isDrumTrack {
                            Text(
                                "Drums · \(track.drumDetectionReason)"
                            )
                            .font(.caption2)
                            .foregroundStyle(.orange)
                        }
                    }
                    .frame(width: InspectorColumns.name, alignment: .leading)
                    Menu {
                        Button("Auto Detect") {
                            appState.overrideTrackDrum(
                                nil,
                                index: Int(track.trackIndex)
                            )
                        }
                        Button("Force Drums") {
                            appState.overrideTrackDrum(
                                true,
                                index: Int(track.trackIndex)
                            )
                        }
                        Button("Force Melodic") {
                            appState.overrideTrackDrum(
                                false,
                                index: Int(track.trackIndex)
                            )
                        }
                    } label: {
                        Text(
                            appState.optimizer
                                .drumTrackOverrides[
                                    Int(track.trackIndex)
                                ].map {
                                    $0 ? "Drums" : "Melodic"
                                } ?? "Auto"
                        )
                        .font(.caption)
                    }
                    .frame(width: 82, alignment: .leading)

                    Group {
                        if track.canAssignTrackSample {
                            SamplePickerMenu(
                                samples:
                                    analysis.bundledSamples,
                                title: sampleMenuTitle(track),
                                pairedLabels:
                                    appState
                                        .pairedTracks(
                                            with: Int(track.trackIndex)
                                        )
                                        .map { "Track #\($0)" }
                            ) { path in
                                appState.selectSample(
                                    path,
                                    forTrack:
                                        Int(track.trackIndex)
                                )
                            }
                            .frame(width: InspectorColumns.sample)
                        } else {
                            Label(
                                "Per-piece in Drums",
                                systemImage: "drum"
                            )
                            .font(.caption)
                            .foregroundStyle(.secondary)
                            .frame(
                                width: InspectorColumns.sample,
                                alignment: .leading
                            )
                        }
                    }
                    SoundFontSampleView(
                        useSoundFont:
                            appState.optimizer.useSoundFontForSpc || !track.assignedSamplePath.isEmpty,
                        presetName: track.soundFontPresetName,
                        sampleCount: max(track.soundFontSampleCount, track.assignedSamplePath.isEmpty ? 0 : 1),
                        sampleBytes: track.soundFontSampleBytes,
                        cached: track.soundFontCached,
                        waveform: appState.rowWaveform(
                            assignedSamplePath: displayedPath(track),
                            fallback: track.soundFontWaveform
                        ),
                        loops: track.soundFontLoops,
                        loopStart: track.soundFontLoopStart,
                        loopEnd: track.soundFontLoopEnd,
                        progress:
                            appState.isConvertingSamples
                            ? appState.rowProgress[
                                "track:\(track.trackIndex)"
                            ]
                            : nil,
                        canEdit:
                            track.soundFontSampleCount > 0 ||
                            !track.assignedSamplePath.isEmpty,
                        onEdit: {
                            appState.sendTracksToBRRPreview(
                                [Int(track.trackIndex)]
                            )
                        }
                    )
                    SampleRateCapMenu(
                        hz: appState.optimizer
                            .trackSampleRateCaps[
                                Int(track.trackIndex)
                            ]
                    ) { hz in
                        appState.setTrackSampleRateCap(
                            hz,
                            trackIndex: Int(track.trackIndex)
                        )
                    }
                    Button {
                        appState.auditionMidiNote(
                            trackIndex:
                                Int(
                                    track.trackIndex
                                ),
                            midiNote:
                                Int(
                                    track
                                        .representativeMidiNote
                                )
                        )
                    } label: {
                        Label(
                            appState.formatName,
                            systemImage:
                                "music.note"
                        )
                    }
                    .disabled(
                        track.noteCount == 0 ||
                        appState.optimizer
                            .soundFontPath.isEmpty
                    )
                    .frame(width: InspectorColumns.midiNote, alignment: .leading)
                    Button {
                        if appState.usesSoundFontSample(
                            track.soundFontSampleCount
                        ) {
                            appState.auditionSoundFontRow(
                                rowKey:
                                    "track:\(track.trackIndex)",
                                midiNote:
                                    Int(
                                        track
                                            .representativeMidiNote
                                    )
                            )
                        } else if !track.assignedSamplePath
                            .isEmpty {
                            appState.auditionBrrNote(
                                samplePath:
                                    track
                                        .assignedSamplePath,
                                midiNote:
                                    Int(
                                        track
                                            .representativeMidiNote
                                    ),
                                percussion: false
                            )
                        }
                    } label: {
                        Label(
                            "BRR",
                            systemImage:
                                "waveform"
                        )
                    }
                    .disabled(
                        !appState.usesSoundFontSample(
                            track.soundFontSampleCount
                        ) &&
                        track
                            .assignedSamplePath
                            .isEmpty
                    )
                    .frame(width: InspectorColumns.brrNote, alignment: .leading)
                    HStack(spacing: 4) {
                        let octave =
                            appState.optimizer
                                .trackOctaveOffsets[
                                    Int(track.trackIndex)
                                ] ?? 0
                        Text(
                            octave > 0
                                ? "+\(octave)"
                                : "\(octave)"
                        )
                        .font(.caption.monospacedDigit())
                        .frame(width: 22)
                        Stepper(
                            "",
                            value: Binding(
                                get: { octave },
                                set: {
                                    appState
                                        .setTrackOctaveOffset(
                                            $0,
                                            trackIndex:
                                                Int(
                                                    track
                                                        .trackIndex
                                                )
                                        )
                                }
                            ),
                            in: -4...4
                        )
                        .labelsHidden()
                    }
                    .help("Track octave shift")
                    .disabled(track.isDrumTrack)
                    .frame(width: InspectorColumns.octave, alignment: .leading)
                    Text("Ch \(track.midiChannels)")
                        .font(.caption.monospacedDigit())
                        .frame(width: InspectorColumns.channel, alignment: .leading)
                    Text("\(track.noteCount) notes")
                        .font(.caption)
                        .foregroundStyle(.secondary)
                        .frame(width: InspectorColumns.notes, alignment: .trailing)
                    Button {
                        appState.toggleTrackPreview(
                            Int(track.trackIndex)
                        )
                    } label: {
                        Image(
                            systemName:
                                appState
                                    .isPreviewPlaying &&
                                appState
                                    .playingTrackIndex ==
                                    Int(track.trackIndex)
                                ? "stop.fill"
                                : "play.fill"
                        )
                        .frame(width: InspectorColumns.preview)
                    }
                    .disabled(
                        appState.optimizer
                            .soundFontPath.isEmpty
                    )
                    .help(
                        "Preview this track with the loaded SoundFont"
                    )
                    Menu {
                        if track.effects.isEmpty {
                            Text("No \(appState.formatName) effects")
                        } else {
                            ForEach(
                                track.effects,
                                id: \.effectId
                            ) { effect in
                                let isDisabled =
                                    appState.optimizer
                                        .disabledTrackEffects[
                                            Int(
                                                track.trackIndex
                                            )
                                        ]?.contains(
                                            Int(
                                                effect.effectId
                                            )
                                        ) == true
                                Menu(
                                    "\(effect.name) · \(isDisabled ? "Off" : "\(effect.eventCount) On")"
                                ) {
                                    Button(
                                        "On"
                                    ) {
                                        appState
                                            .setTrackEffectEnabled(
                                                true,
                                                trackIndex:
                                                    Int(
                                                        track.trackIndex
                                                    ),
                                                effectId:
                                                    Int(
                                                        effect.effectId
                                                    )
                                            )
                                    }
                                    Button(
                                        "Off"
                                    ) {
                                        appState
                                            .setTrackEffectEnabled(
                                                false,
                                                trackIndex:
                                                    Int(
                                                        track.trackIndex
                                                    ),
                                                effectId:
                                                    Int(
                                                        effect.effectId
                                                    )
                                            )
                                    }
                                }
                            }
                        }
                    } label: {
                        Text(
                            "Effects (\(track.effects.count))"
                        )
                    }
                    .frame(width: InspectorColumns.effects)
                    }
                    .opacity(
                        track.enabled ? 1 : 0.45
                    )
                }
            }
            }
        }
        .padding()
        .background(.background, in: RoundedRectangle(cornerRadius: 10))
        .overlay(
            RoundedRectangle(cornerRadius: 10)
                .stroke(.quaternary)
        )
    }
}

/// A GM program the procedural synth renders, from the core table through the bridge.
struct ProceduralProgramOption: Identifiable {
    let gm: Int
    let name: String
    let wave: String

    var id: Int { gm }
    var path: String { "procedural:\(gm)" }

    /// The menu group for the program's General MIDI family.
    var family: String {
        switch gm {
        case 16...23: return "Organs & Reeds"
        case 38...39: return "Bass"
        case 80...87: return "Leads"
        case 88...95: return "Pads"
        default: return "FX"
        }
    }
}

enum ProceduralSynthCatalog {
    static let familyOrder = ["Organs & Reeds", "Bass", "Leads", "Pads", "FX"]

    static let programs: [ProceduralProgramOption] =
        (Midi2SpcBridge.proceduralPrograms() as? [[String: Any]] ?? []).compactMap { entry in
            guard let gm = entry["gm"] as? Int,
                  let name = entry["name"] as? String,
                  let wave = entry["wave"] as? String else {
                return nil
            }
            return ProceduralProgramOption(gm: gm, name: name, wave: wave)
        }

    /// Label for a procedural assignment path, or nil for any other path.
    static func title(forPath path: String) -> String? {
        let prefix = "procedural:"
        guard path.hasPrefix(prefix),
              let gm = Int(path.dropFirst(prefix.count)),
              let program = programs.first(where: { $0.gm == gm }) else {
            return nil
        }
        return "Procedural · \(program.name)"
    }
}

/// Identity of the sample a path plays. SoundFont paths ignore their pitch shift, so shifted rows still pair.
func sampleIdentity(_ path: String) -> String {
    if let index = soundFontSampleIndex(fromPath: path) {
        return soundFontSamplePath(index: index, cents: 0)
    }
    return path
}

/// Assignment path of a SoundFont sample, with an optional pitch shift in cents.
func soundFontSamplePath(index: Int, cents: Int) -> String {
    cents == 0 ? "soundfont:\(index)" : "soundfont:\(index):\(cents)"
}

func soundFontSampleIndex(fromPath path: String) -> Int? {
    let parts = path.split(separator: ":", omittingEmptySubsequences: false)
    guard parts.count >= 2, parts[0] == "soundfont" else {
        return nil
    }
    return Int(parts[1])
}

func soundFontShiftCents(fromPath path: String) -> Int {
    let parts = path.split(separator: ":", omittingEmptySubsequences: false)
    guard parts.count >= 3 else {
        return 0
    }
    return Int(parts[2]) ?? 0
}

struct SoundFontSampleOption: Identifiable {
    let index: Int
    let name: String
    let rootKey: Int
    let seconds: Double
    let loops: Bool

    var id: Int { index }
}

struct SoundFontPresetOption: Identifiable {
    let bank: Int
    let program: Int
    let name: String
    let samples: [SoundFontSampleOption]

    var id: String { "\(bank):\(program)" }

    var title: String {
        let label = bank == 128
            ? "Percussion"
            : "Bank \(bank) · \(program)"
        return name.isEmpty ? label : "\(label) · \(name)"
    }
}

/// Menu options from the bridge's preset catalog.
func soundFontPresetOptions(from raw: [[String: Any]]) -> [SoundFontPresetOption] {
    raw.compactMap { preset in
        guard let bank = (preset["bank"] as? NSNumber)?.intValue,
              let program = (preset["program"] as? NSNumber)?.intValue else {
            return nil
        }
        let rawSamples = preset["samples"] as? [[String: Any]] ?? []
        let samples: [SoundFontSampleOption] = rawSamples.compactMap { sample in
            guard let index = (sample["index"] as? NSNumber)?.intValue else {
                return nil
            }
            let frames = (sample["frames"] as? NSNumber)?.doubleValue ?? 0
            let rate = max(1, (sample["sampleRate"] as? NSNumber)?.doubleValue ?? 1)
            return SoundFontSampleOption(
                index: index,
                name: sample["name"] as? String ?? "Sample \(index)",
                rootKey: (sample["rootKey"] as? NSNumber)?.intValue ?? 60,
                seconds: frames / rate,
                loops: (sample["loops"] as? NSNumber)?.boolValue ?? false
            )
        }
        return SoundFontPresetOption(
            bank: bank,
            program: program,
            name: preset["name"] as? String ?? "",
            samples: samples
        )
    }
}

final class SampleMenuNode: Identifiable {
    let id: String
    let name: String
    var children: [String: SampleMenuNode] = [:]
    var samples: [Midi2SpcBundledSample] = []

    init(id: String, name: String) {
        self.id = id
        self.name = name
    }
}

struct SamplePickerMenu: View {
    @EnvironmentObject var appState: AppState
    let samples: [Midi2SpcBundledSample]
    let title: String
    var rootCategory: String?
    // Labels of the other rows that share this row's sample, for the Paired entry.
    var pairedLabels: [String] = []
    let onSelect: (String?) -> Void

    private var rootNodes: [SampleMenuNode] {
        let root = SampleMenuNode(id: "", name: "")
        for sample in samples {
            var node = root
            var path = ""
            var categories =
                Array(sample.categories)
            if let rootCategory {
                guard categories.first ==
                        rootCategory else {
                    continue
                }
                categories.removeFirst()
            }
            for category in categories {
                path += (path.isEmpty ? "" : "/") +
                        (category as String)
                if node.children[category] == nil {
                    node.children[category] =
                        SampleMenuNode(
                            id: path,
                            name: category
                        )
                }
                node = node.children[category]!
            }
            node.samples.append(sample)
        }
        return root.children.values.sorted {
            $0.name.localizedCaseInsensitiveCompare(
                $1.name
            ) == .orderedAscending
        }
    }

    private var proceduralMenu: some View {
        Menu("Procedural Synth") {
            Toggle(
                "Use When ARAM Is Full",
                isOn: Binding(
                    get: {
                        appState.optimizer.proceduralFallback
                    },
                    set: {
                        appState.setProceduralFallback($0)
                    }
                )
            )
            Divider()
            ForEach(ProceduralSynthCatalog.familyOrder, id: \.self) { family in
                Menu(family) {
                    ForEach(
                        ProceduralSynthCatalog.programs.filter {
                            $0.family == family
                        }
                    ) { program in
                        Button("\(program.name) · \(program.wave)") {
                            onSelect(program.path)
                        }
                    }
                }
            }
        }
    }

    private var soundFontMenu: some View {
        Menu("SoundFont") {
            if appState.soundFontCatalog.isEmpty {
                Text(
                    appState.optimizer.soundFontPath.isEmpty
                        ? "No SoundFont loaded"
                        : "No SoundFont samples"
                )
            }
            ForEach(
                appState.soundFontCatalog.sorted { lhs, rhs in
                    // Drum kits lead the list for percussion rows, and trail it for melodic rows.
                    let lhsDrum = lhs.bank == 128
                    let rhsDrum = rhs.bank == 128
                    if lhsDrum != rhsDrum {
                        return rootCategory != nil ? lhsDrum : !lhsDrum
                    }
                    if lhs.bank != rhs.bank {
                        return lhs.bank < rhs.bank
                    }
                    return lhs.program < rhs.program
                }
            ) { preset in
                Menu(preset.title) {
                    ForEach(preset.samples) { sample in
                        Button(
                            "\(sample.name) · root \(noteName(sample.rootKey)) · \(String(format: "%.2f", sample.seconds)) s\(sample.loops ? " · loops" : "")"
                        ) {
                            onSelect(soundFontSamplePath(index: sample.index, cents: 0))
                        }
                    }
                }
            }
        }
    }

    private var pairedMenu: some View {
        Menu("Paired") {
            if pairedLabels.isEmpty {
                Text("Not paired")
            } else {
                ForEach(pairedLabels, id: \.self) { label in
                    Text(label)
                }
            }
        }
    }

    private func noteName(_ key: Int) -> String {
        let names = ["C", "C#", "D", "D#", "E", "F", "F#", "G", "G#", "A", "A#", "B"]
        return "\(names[((key % 12) + 12) % 12])\(key / 12 - 1)"
    }

    var body: some View {
        Menu {
            Button("Automatic / GM Fallback") {
                onSelect(nil)
            }
            if rootCategory == nil {
                proceduralMenu
            }
            Menu("Bundled") {
                ForEach(rootNodes) { node in
                    SampleCategoryMenu(
                        node: node,
                        onSelect: onSelect
                    )
                }
            }
            soundFontMenu
            Divider()
            pairedMenu
        } label: {
            Label(title, systemImage: "waveform")
                .lineLimit(1)
                .truncationMode(.middle)
        }
    }
}

struct SampleCategoryMenu: View {
    let node: SampleMenuNode
    let onSelect: (String?) -> Void

    var body: some View {
        Menu(node.name) {
            ForEach(
                node.children.values.sorted {
                    $0.name.localizedCaseInsensitiveCompare(
                        $1.name
                    ) == .orderedAscending
                }
            ) { child in
                SampleCategoryMenu(
                    node: child,
                    onSelect: onSelect
                )
            }
            if !node.children.isEmpty &&
               !node.samples.isEmpty {
                Divider()
            }
            ForEach(
                node.samples.sorted {
                    $0.displayName
                        .localizedCaseInsensitiveCompare(
                            $1.displayName
                        ) == .orderedAscending
                },
                id: \.relativePath
            ) { sample in
                Button(
                    "\(sample.displayName) · \(sample.byteCount) B"
                ) {
                    onSelect(sample.relativePath)
                }
            }
        }
    }
}

struct DrumPercussionInspector: View {
    @EnvironmentObject var appState: AppState
    let analysis: Midi2SpcAnalysis
    @State private var isExpanded = true

    private var enabledPieceCount: Int {
        analysis.drumKit.filter { piece in
            !appState.optimizer.mutedDrumNotes.contains(
                Int(piece.noteNumber)
            )
        }.count
    }

    // The explicit assignment, else nil when the compile used an automatic SoundFont sample, else the bundled match.
    private func samplePath(
        _ piece: Midi2SpcDrumPieceUsage
    ) -> String? {
        if let explicit = appState.optimizer
            .drumSampleAssignments[Int(piece.noteNumber)] {
            return explicit
        }
        if !piece.soundFontSampleName.isEmpty {
            return nil
        }
        return piece.assignedSamplePath.isEmpty
            ? nil
            : piece.assignedSamplePath
    }

    private func sampleName(
        _ piece: Midi2SpcDrumPieceUsage
    ) -> String {
        guard let path = samplePath(piece) else {
            return piece.soundFontSampleName.isEmpty
                ? "Automatic"
                : "Auto · \(piece.soundFontSampleName)"
        }
        if path.hasPrefix("soundfont:") {
            return appState.assignedSampleTitle(path)
        }
        if path.hasPrefix("/") {
            return modifiedSampleTitle(path, fallback: piece.soundFontPresetName.isEmpty ? piece.name : piece.soundFontPresetName)
        }
        return ((path as NSString)
            .deletingPathExtension as NSString)
            .lastPathComponent
    }

    // Rows that share one sample show its name with an asterisk.
    private func drumSampleMenuTitle(
        _ piece: Midi2SpcDrumPieceUsage
    ) -> String {
        let title = sampleName(piece)
        return appState.pairedDrums(with: Int(piece.noteNumber)).isEmpty
            ? title
            : "\(title) *"
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                Button {
                    isExpanded.toggle()
                } label: {
                    Image(
                        systemName:
                            isExpanded
                            ? "chevron.down"
                            : "chevron.right"
                    )
                    .font(.caption.bold())
                }
                .buttonStyle(.plain)
                .help(isExpanded ? "Collapse" : "Expand")
                Text("Drums & Percussion")
                    .font(.headline)
                Spacer()
                Text(
                    "\(analysis.drumKit.count) pieces · " +
                    "\(enabledPieceCount) enabled"
                )
                .font(.caption)
                .foregroundStyle(.secondary)
                Button(appState.optimizer.disablePercussionNotes ? "Disabled" : "Disable") {
                    appState.optimizer.disablePercussionNotes.toggle()
                    appState.configurationDidChange()
                }
                .tint(appState.optimizer.disablePercussionNotes ? .red : .accentColor)
                .buttonStyle(.borderedProminent)
            }

            if isExpanded {
            HStack {
                Text("Drum row estimates (may share samples): \(analysis.drumKit.reduce(0) { $0 + $1.projectedBrrBytes }) B")
                if appState.optimizer.enableDrumBaking {
                    Text("Additional baked combinations: \(analysis.bakedDrumBytes) B")
                }
            }
            .font(.caption.monospacedDigit())
            .foregroundStyle(.secondary)

            HStack {
                Button {
                    let selectable =
                        Set(
                            analysis.drumKit.map {
                                Int($0.noteNumber)
                            }
                        )
                    appState.setAllDrumsSelected(
                        !selectable.subtracting(
                            appState
                                .selectedDrumNotes
                        ).isEmpty
                    )
                } label: {
                    Label(
                        "Select All / None",
                        systemImage:
                            "checklist"
                    )
                }
                Button("Auto Assign Single Sample to Family") {
                    appState.autoAssignDrumFamily()
                }
                .disabled(appState.selectedDrumNotes.count < 2)
                .help("Uses one SoundFont sample for the selected drums, shifted in pitch to match each drum's own sample")
                Spacer()
                if !appState.selectedDrumNotes.isEmpty {
                    Menu("Multi-Percussion options") {
                        SamplePickerMenu(
                            samples:
                                analysis.bundledSamples,
                            title: "Assign Sample",
                            rootCategory:
                                "Drum Kit"
                        ) { path in
                            appState
                                .assignDrumSampleToSelected(
                                    path
                                )
                        }
                        Menu("Assign Same Sample") {
                            ForEach(
                                analysis.drumKit.filter {
                                    appState.selectedDrumNotes
                                        .contains(Int($0.noteNumber))
                                },
                                id: \.noteNumber
                            ) { piece in
                                Button(
                                    "Note #\(piece.noteNumber) · \(drumSampleMenuTitle(piece))"
                                ) {
                                    appState.assignSameSampleToSelectedDrums(
                                        fromNote: Int(piece.noteNumber)
                                    )
                                }
                            }
                        }
                        Divider()
                        Menu("Sample Rate") {
                            SampleRateCapButtons { hz in
                                appState
                                    .setSampleRateCapForSelectedDrums(
                                        hz
                                    )
                            }
                        }
                        Divider()
                        Button("Merge Drum Tracks") {
                            let tracks =
                                analysis.tracks
                                    .filter(\.isDrumTrack)
                                    .map {
                                        Int($0.trackIndex)
                                    }
                            appState.selectedSampleTracks =
                                Set(tracks)
                            appState.mergeSelectedTracks()
                        }
                        Divider()
                        Button("Edit Selected in BRRPreview") {
                            appState.sendTracksToBRRPreview(
                                Array(appState.selectedSampleTracks)
                            )
                        }
                    }
                }
            }

            if analysis.drumKit.isEmpty {
                Text("No percussion notes were auto-detected.")
                    .font(.caption)
                    .foregroundStyle(.secondary)
                    .frame(maxWidth: .infinity, alignment: .leading)
            } else {
                Grid(
                    alignment: .leading,
                    horizontalSpacing: 10,
                    verticalSpacing: 6
                ) {
                GridRow {
                    Text("Select")
                        .frame(width: InspectorColumns.select, alignment: .leading)
                    Text("On")
                        .frame(width: InspectorColumns.enabled, alignment: .leading)
                    Text("#")
                        .frame(width: InspectorColumns.number, alignment: .leading)
                    Text("Piece")
                        .frame(width: InspectorColumns.name, alignment: .leading)
                    Text("Category")
                        .frame(width: InspectorColumns.type, alignment: .leading)
                    Text("Sample")
                        .frame(width: InspectorColumns.sample, alignment: .leading)
                    Text("SoundFont")
                        .frame(width: InspectorColumns.soundFont, alignment: .leading)
                    Text("Max Rate")
                        .frame(width: InspectorColumns.sampleRate, alignment: .leading)
                    Text("\(appState.formatName) Note")
                        .frame(width: InspectorColumns.midiNote, alignment: .leading)
                    Text("BRR Note")
                        .frame(width: InspectorColumns.brrNote, alignment: .leading)
                    Text("Octave")
                        .frame(width: InspectorColumns.octave, alignment: .leading)
                    Text("Hits")
                        .frame(width: InspectorColumns.channel, alignment: .leading)
                    Text("Bytes")
                        .frame(width: InspectorColumns.notes, alignment: .leading)
                }
                .font(.caption2.bold())
                .foregroundStyle(.secondary)
                .lineLimit(1)

                ForEach(
                    Array(analysis.drumKit.enumerated()),
                    id: \.element.noteNumber
                ) { _, piece in
                    GridRow {
                        Button {
                            let note =
                                Int(piece.noteNumber)
                            if appState.selectedDrumNotes
                                .contains(note) {
                                appState
                                    .selectedDrumNotes
                                    .remove(note)
                            } else {
                                appState
                                    .selectedDrumNotes
                                    .insert(note)
                            }
                        } label: {
                            Image(
                                systemName:
                                    appState
                                        .selectedDrumNotes
                                        .contains(
                                            Int(piece.noteNumber)
                                        )
                                        ? "checkmark.square.fill"
                                        : "square"
                            )
                        }
                        .buttonStyle(.borderless)
                        .help(
                            "Select for Multi-Percussion options"
                        )
                        .frame(width: InspectorColumns.select, alignment: .leading)

                        Toggle(
                            "",
                            isOn: Binding(
                                get: {
                                    !appState.optimizer
                                        .mutedDrumNotes.contains(
                                            Int(piece.noteNumber)
                                        )
                                },
                                set: {
                                    appState.setDrumNoteEnabled(
                                        $0,
                                        note: Int(piece.noteNumber)
                                    )
                                }
                            )
                        )
                        .labelsHidden()
                        .toggleStyle(.checkbox)
                        .frame(width: InspectorColumns.enabled, alignment: .leading)

                        Text("#\(piece.noteNumber)")
                            .font(.system(.caption, design: .monospaced))
                            .frame(width: InspectorColumns.number, alignment: .leading)
                        Text(piece.name)
                            .lineLimit(1)
                            .frame(width: InspectorColumns.name, alignment: .leading)
                        Text(piece.category)
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                            .lineLimit(1)
                            .frame(width: InspectorColumns.type, alignment: .leading)
                        SamplePickerMenu(
                            samples:
                                analysis.bundledSamples,
                            title: drumSampleMenuTitle(piece),
                            rootCategory:
                                "Drum Kit",
                            pairedLabels:
                                appState
                                    .pairedDrums(
                                        with: Int(piece.noteNumber)
                                    )
                                    .map { "Note #\($0)" }
                        ) { path in
                            appState.selectDrumSample(
                                path,
                                note:
                                    Int(piece.noteNumber)
                            )
                        }
                        .frame(width: InspectorColumns.sample)
                        SoundFontSampleView(
                            useSoundFont:
                                appState.optimizer.useSoundFontForSpc || !piece.assignedSamplePath.isEmpty,
                            presetName: piece.soundFontPresetName,
                            sampleCount: max(piece.soundFontSampleCount, piece.assignedSamplePath.isEmpty ? 0 : 1),
                            sampleBytes: piece.soundFontSampleBytes,
                            cached: piece.soundFontCached,
                            waveform: appState.rowWaveform(
                                assignedSamplePath: samplePath(piece) ?? "",
                                fallback: piece.soundFontWaveform
                            ),
                            loops: piece.soundFontLoops,
                            loopStart: piece.soundFontLoopStart,
                            loopEnd: piece.soundFontLoopEnd,
                            progress:
                                appState.isConvertingSamples
                                ? appState.rowProgress[
                                    "drum:\(piece.noteNumber)"
                                ]
                                : nil,
                            canEdit:
                                piece.soundFontSampleCount > 0 ||
                                !piece.assignedSamplePath.isEmpty,
                            onEdit: {
                                appState.sendDrumsToBRRPreview(
                                    [Int(piece.noteNumber)]
                                )
                            }
                        )
                        SampleRateCapMenu(
                            hz: appState.optimizer
                                .drumSampleRateCaps[
                                    Int(piece.noteNumber)
                                ]
                        ) { hz in
                            appState.setDrumSampleRateCap(
                                hz,
                                note: Int(piece.noteNumber)
                            )
                        }
                        Button {
                            let track =
                                analysis.tracks
                                    .first(
                                        where: {
                                            $0.isDrumTrack
                                        }
                                    )
                            if let track {
                                appState.auditionMidiNote(
                                    trackIndex:
                                        Int(
                                            track
                                                .trackIndex
                                        ),
                                    midiNote:
                                        Int(
                                            piece
                                                .noteNumber
                                        )
                                )
                            }
                        } label: {
                            Label(
                                appState.formatName,
                                systemImage:
                                    "music.note"
                            )
                        }
                        .disabled(
                            appState.optimizer
                                .soundFontPath
                                .isEmpty
                        )
                        .frame(width: InspectorColumns.midiNote, alignment: .leading)
                        let drumNote =
                            Int(piece.noteNumber)
                        let octave =
                            appState.optimizer
                                .drumOctaveOffsets[
                                    drumNote
                                ] ?? 0
                        Button {
                            if appState.usesSoundFontSample(
                                piece.soundFontSampleCount
                            ) {
                                appState.auditionSoundFontRow(
                                    rowKey:
                                        "drum:\(drumNote)",
                                    midiNote: drumNote
                                )
                            } else if let path =
                                samplePath(piece) {
                                appState
                                    .auditionBrrNote(
                                        samplePath:
                                            path,
                                        midiNote:
                                            drumNote,
                                        percussion:
                                            true,
                                        octaveOffset:
                                            octave
                                    )
                            }
                        } label: {
                            Label(
                                "BRR",
                                systemImage:
                                    "waveform"
                            )
                        }
                        .disabled(
                            !appState.usesSoundFontSample(
                                piece.soundFontSampleCount
                            ) &&
                            samplePath(piece) == nil
                        )
                        .frame(width: InspectorColumns.brrNote, alignment: .leading)
                        HStack(spacing: 2) {
                            Button {
                                let next =
                                    max(-4, octave - 1)
                                appState
                                    .setDrumOctaveOffset(
                                        next,
                                        note: drumNote
                                    )
                                if let path =
                                    samplePath(piece) {
                                    appState
                                        .auditionBrrNote(
                                            samplePath:
                                                path,
                                            midiNote:
                                                drumNote,
                                            percussion:
                                                true,
                                            octaveOffset:
                                                next
                                        )
                                }
                            } label: {
                                Image(
                                    systemName:
                                        "minus"
                                )
                            }
                            .disabled(octave <= -4)
                            Text(
                                octave > 0
                                    ? "+\(octave)"
                                    : "\(octave)"
                            )
                            .font(
                                .caption
                                    .monospacedDigit()
                            )
                            .frame(width: 24)
                            Button {
                                let next =
                                    min(4, octave + 1)
                                appState
                                    .setDrumOctaveOffset(
                                        next,
                                        note: drumNote
                                    )
                                if let path =
                                    samplePath(piece) {
                                    appState
                                        .auditionBrrNote(
                                            samplePath:
                                                path,
                                            midiNote:
                                                drumNote,
                                            percussion:
                                                true,
                                            octaveOffset:
                                                next
                                        )
                                }
                            } label: {
                                Image(
                                    systemName:
                                        "plus"
                                )
                            }
                            .disabled(octave >= 4)
                        }
                        .help(
                            "BRR percussion octave shift; previews the new pitch"
                        )
                        .frame(width: InspectorColumns.octave, alignment: .leading)
                        Text("\(piece.hitCount) hits")
                            .font(.caption.monospacedDigit())
                            .frame(width: InspectorColumns.channel, alignment: .leading)
                        Text("\(piece.projectedBrrBytes) B")
                            .font(.caption.monospacedDigit())
                            .foregroundStyle(.secondary)
                            .frame(width: InspectorColumns.notes, alignment: .leading)
                    }
                }
                }
            }
            }
        }
        .padding()
        .background(.background, in: RoundedRectangle(cornerRadius: 10))
        .overlay(
            RoundedRectangle(cornerRadius: 10)
                .stroke(.quaternary)
        )
    }
}

struct OptimizerSidebar: View {
    @EnvironmentObject var appState: AppState
    @Environment(\.openWindow) private var openWindow

    // Indeterminate (nil) for analysis and export; a fraction while converting.
    private var taskFraction: Double? {
        appState.activeTaskTitle == nil
            ? 0
            : appState.conversionFraction
    }

    // Binds an optimizer setting and re-analyzes the song when it changes.
    private func optimizerBinding<Value>(
        _ keyPath: ReferenceWritableKeyPath<OptimizerConfig, Value>
    ) -> Binding<Value> {
        Binding(
            get: { appState.optimizer[keyPath: keyPath] },
            set: {
                appState.optimizer[keyPath: keyPath] = $0
                appState.configurationDidChange()
            }
        )
    }

    private func gainText(_ gainsDb: [NSNumber]) -> String {
        gainsDb.map { gain in
            let db = gain.doubleValue
            let linear = pow(10, db / 40)
            return String(format: "%.2fx (%.2f dB)", linear, db)
        }
        .joined(separator: " : ")
    }

    @ViewBuilder
    private var drumBakeSummary: some View {
        if let analysis = appState.analysis,
           appState.optimizer.enableDrumBaking {
            if analysis.bakedDrumCombos.isEmpty {
                Text(appState.optimizer.useSoundFontForSpc
                     ? "No SoundFont drum pieces repeat often enough to bake."
                     : "No drum pieces repeat often enough to bake.")
                    .font(.caption2)
                    .foregroundStyle(.secondary)
            } else {
                ForEach(
                    Array(analysis.bakedDrumCombos.enumerated()),
                    id: \.offset
                ) { _, combo in
                    VStack(alignment: .leading, spacing: 2) {
                        Text(
                            combo.notes.joined(separator: " + ")
                        )
                        .font(.caption.bold())
                        .lineLimit(1)
                        Text(gainText(combo.gainsDb))
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                            .lineLimit(2)
                        Text(
                            "\(combo.hitCount) hits · \(combo.voicesSaved) voices saved · \(combo.brrBytes) B"
                        )
                        .font(.caption2.monospacedDigit())
                        .foregroundStyle(.secondary)
                    }
                }
                Text(
                    "Total \(analysis.bakedDrumBytes) B · \(analysis.drumTriggersSaved) triggers saved"
                )
                .font(.caption.monospacedDigit())
            }
        }
    }

    var body: some View {
        ScrollView {
            VStack(alignment: .leading, spacing: 14) {
                Text("Optimizer")
                    .font(.title2.bold())

                if appState.loadedMidiURL == nil {
                    VStack(alignment: .leading, spacing: 10) {
                        Text("Load a MIDI file or tracker module to set its optimizer options.")
                            .font(.callout)
                            .foregroundStyle(.secondary)
                            .fixedSize(horizontal: false, vertical: true)
                        Button("Load MIDI / Module") {
                            appState.openMIDI()
                        }
                        .buttonStyle(.borderedProminent)
                    }
                } else {

                Toggle(
                    "Auto-fit optimizations to ARAM",
                    isOn: $appState.optimizer.autoFitToAram
                )
                .onChange(
                    of: appState.optimizer.autoFitToAram
                ) { _ in
                    appState.runAutoFit()
                }
                if !appState.autoFitStatus.isEmpty {
                    Text(appState.autoFitStatus)
                        .font(.caption)
                        .foregroundStyle(.secondary)
                }

                HStack {
                    Button {
                        appState
                            .disableAllOptimizations()
                    } label: {
                        Label(
                            "Disable All Optimizations",
                            systemImage:
                                "function"
                        )
                    }
                    .buttonStyle(.bordered)

                    Button {
                        appState.resetAllSettings()
                    } label: {
                        Label(
                            "Reset All",
                            systemImage:
                                "arrow.counterclockwise"
                        )
                    }
                    .buttonStyle(.bordered)
                    .tint(.red)
                }

                HStack(spacing: 8) {
                    VStack(alignment: .leading, spacing: 2) {
                        Text(appState.activeTaskTitle ?? "Idle")
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                        ProgressView(
                            value: taskFraction,
                            total: 1
                        )
                        .tint(
                            appState.activeTaskTitle == nil
                                ? .gray
                                : .red
                        )
                        .opacity(
                            appState.activeTaskTitle == nil ? 0.35 : 1
                        )
                    }
                    Button("Cancel") {
                        appState.cancelActiveTask()
                    }
                    .buttonStyle(.bordered)
                    .disabled(appState.activeTaskTitle == nil)
                }

                Text(
                    "Reset clears the loaded file, preview engine, SoundFont, generated SPC data, sample assignments, and every optimizer setting."                )
                .font(.caption2)
                .foregroundStyle(.secondary)

                if !appState.loadedSongIsTracker {
                GroupBox("SoundFont") {
                    VStack(
                        alignment: .leading,
                        spacing: 8
                    ) {
                        Button {
                            appState.loadSoundFont()
                        } label: {
                            Label(
                                "Load SoundFont (.sf2 / .sf3)",
                                systemImage:
                                    "waveform.badge.plus"
                            )
                        }
                        Button {
                            appState.convertSongSoundFontSamples()
                        } label: {
                            Label(
                                "Convert SoundFont to BRR…",
                                systemImage:
                                    "square.stack.3d.up"
                            )
                        }
                        .help(
                            "Encode this song's SoundFont samples into the cache, with per-row progress."
                        )
                        .disabled(
                            appState.optimizer
                                .soundFontPath.isEmpty ||
                            appState.analysis == nil ||
                            appState.isConvertingSamples
                        )
                        if !appState.soundFontConversionStatus.isEmpty {
                            Text(appState.soundFontConversionStatus)
                                .font(.caption2)
                                .foregroundStyle(.secondary)
                                .fixedSize(horizontal: false, vertical: true)
                        }
                        Button {
                            openWindow(
                                id: "soundfont-converter"
                            )
                        } label: {
                            Label(
                                "Batch Convert Entire SoundFont…",
                                systemImage:
                                    "square.stack.3d.down.right"
                            )
                        }
                        .disabled(
                            appState.optimizer
                                .soundFontPath.isEmpty
                        )
                        Toggle(
                            "Reuse converted samples",
                            isOn:
                                $appState.optimizer
                                    .useSoundFontCache
                        )
                        .disabled(
                            appState.optimizer
                                .soundFontPath.isEmpty
                        )
                        .onChange(
                            of: appState.optimizer
                                .useSoundFontCache
                        ) { _ in
                            appState
                                .configurationDidChange()
                        }
                        Text(
                            appState.analysis?
                                .soundFontName
                                ?? (appState.optimizer
                                    .soundFontPath
                                    .isEmpty
                                    ? "No SoundFont loaded"
                                    : URL(fileURLWithPath:
                                        appState.optimizer
                                            .soundFontPath
                                      ).lastPathComponent)
                        )
                        .font(.caption)
                        .foregroundStyle(.secondary)
                        .lineLimit(1)
                        .truncationMode(.middle)
                        if let presets =
                            appState.analysis?
                                .soundFontPresetCount,
                           presets > 0 {
                            Text(
                                "\(presets) presets available"
                            )
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                        }
                        Toggle(
                            "Use SoundFont for SPC samples",
                            isOn:
                                $appState.optimizer
                                    .useSoundFontForSpc
                        )
                        .disabled(
                            appState.optimizer
                                .soundFontPath.isEmpty
                        )
                        .onChange(
                            of: appState.optimizer
                                .useSoundFontForSpc
                        ) { _ in
                            appState
                                .configurationDidChange()
                        }
                        Text(
                            "Original MIDI preview uses the SoundFont regardless. This switch affects generated SPC samples only."
                        )
                        .font(.caption2)
                        .foregroundStyle(.secondary)
                    }
                    .frame(
                        maxWidth: .infinity,
                        alignment: .leading
                    )
                }

                GroupBox("Tracks & Chords") {
                    VStack(alignment: .leading, spacing: 10) {
                        Toggle(
                            "Auto-Assign Bundled BRR Samples",
                            isOn: Binding(
                                get: {
                                    appState.optimizer
                                        .autoAssignBundledSamples
                                },
                                set: {
                                    appState
                                        .toggleAutomaticSamples(
                                            $0
                                        )
                                }
                            )
                        )
                        .help(
                            "Match track/GM instrument names to the closest bundled AddmusicK sample; manual track assignments still win"
                        )
                        Toggle(
                            "Dynamic Sample Octave Switching",
                            isOn:
                                Binding(
                                    get: {
                                        appState.optimizer
                                            .enableDynamicSampleOctaves
                                    },
                                    set: {
                                        appState.optimizer
                                            .enableDynamicSampleOctaves =
                                            $0
                                        appState
                                            .configurationDidChange()
                                    }
                                )
                        )
                        .help(
                            "When a selected sample has C2/C3/C4/C5 siblings, notes switch to the closest octave-specific BRR sample."
                        )

                        Toggle("Remove empty tracks",
                               isOn: $appState.optimizer.removeEmptyTracks)
                            .onChange(
                                of: appState.optimizer.removeEmptyTracks
                            ) { _ in
                                appState.configurationDidChange()
                            }

                        Toggle("Bake Repeated Chords",
                               isOn: $appState.optimizer.enableSampleMerging)
                            .onChange(
                                of: appState.optimizer.enableSampleMerging
                            ) { _ in
                                appState.configurationDidChange()
                            }

                        Toggle("Reuse Transposed Chords",
                               isOn: $appState.optimizer.allowPitchShiftedChordReuse)
                            .disabled(!appState.optimizer.enableSampleMerging)
                            .onChange(
                                of: appState.optimizer.allowPitchShiftedChordReuse
                            ) { _ in
                                appState.configurationDidChange()
                            }
                    }
                    .frame(maxWidth: .infinity, alignment: .leading)
                }

                GroupBox("Drum Hit Baking") {
                    VStack(alignment: .leading, spacing: 10) {
                        Toggle(
                            "Bake Repeated Drum Hits",
                            isOn: optimizerBinding(
                                \.enableDrumBaking
                            )
                        )
                        .help(
                            "Mixes drum pieces that repeatedly play together at similar velocities into one BRR sample, so each hit uses fewer voices."
                        )

                        Group {
                            Stepper(
                                "Budget: \(appState.optimizer.drumBakeBudgetBytes / 1_024) KB",
                                value: optimizerBinding(
                                    \.drumBakeBudgetBytes
                                ),
                                in: 0...65_536,
                                step: 1_024
                            )
                            Stepper(
                                "Min Occurrences: \(appState.optimizer.drumBakeMinHits)",
                                value: optimizerBinding(
                                    \.drumBakeMinHits
                                ),
                                in: 2...20
                            )
                            Stepper(
                                "Onset Window: \(appState.optimizer.drumBakeWindowTicks) ticks",
                                value: optimizerBinding(
                                    \.drumBakeWindowTicks
                                ),
                                in: 0...60
                            )
                            Stepper(
                                String(
                                    format: "Velocity Step: %.1f dB",
                                    appState.optimizer.drumBakeDbStep
                                ),
                                value: optimizerBinding(
                                    \.drumBakeDbStep
                                ),
                                in: 0.5...6,
                                step: 0.5
                            )
                            Picker(
                                "Sample Rate",
                                selection: optimizerBinding(
                                    \.drumBakeSampleRate
                                )
                            ) {
                                Text("16 kHz").tag(16_000)
                                Text("22 kHz").tag(22_050)
                                Text("32 kHz").tag(32_000)
                            }
                        }
                        .disabled(
                            !appState.optimizer.enableDrumBaking
                        )

                        if appState.optimizer.enableDrumBaking {
                            DisclosureGroup("Baking Results") {
                                drumBakeSummary
                            }
                        }
                    }
                    .frame(maxWidth: .infinity, alignment: .leading)
                }

                GroupBox("Voices & Sample Storage") {
                    VStack(alignment: .leading, spacing: 10) {
                        Picker(
                            "Voice Priority",
                            selection: $appState.optimizer.voicePriorityMode
                        ) {
                            ForEach(
                                OptimizerConfig.VoicePriorityMode.allCases
                            ) { mode in
                                Text(mode.rawValue).tag(mode)
                            }
                        }
                        .onChange(
                            of: appState.optimizer.voicePriorityMode
                        ) { _ in
                            appState.configurationDidChange()
                        }

                        Toggle(
                            "Smart Voice Stealing",
                            isOn: $appState.optimizer.enableSmartVoiceStealing
                        )
                        .onChange(
                            of: appState.optimizer.enableSmartVoiceStealing
                        ) { _ in
                            appState.configurationDidChange()
                        }

                        Toggle(
                            "Protect Roots & Melody",
                            isOn: $appState.optimizer.dropInnerChordTonesFirst
                        )
                        .disabled(!appState.optimizer.enableSmartVoiceStealing)
                        .onChange(
                            of: appState.optimizer.dropInnerChordTonesFirst
                        ) { _ in
                            appState.configurationDidChange()
                        }

                        Toggle(
                        "Use All Available Voices",
                        isOn:
                            $appState.optimizer
                                .useAllAvailableVoices
                        )
                        .onChange(
                        of: appState.optimizer
                            .useAllAvailableVoices
                        ) { _ in
                        appState
                            .configurationDidChange()
                        }
                        Text(
                        "Distributes notes across all 8 channels and enables maximum MIDI sustain-tail preservation."
                        )
                        .font(.caption2)
                        .foregroundStyle(.secondary)

                        Toggle(
                            "Play All SoundFont Layers",
                            isOn:
                                $appState.optimizer
                                    .playAllSoundFontLayers
                        )
                        .onChange(
                            of: appState.optimizer
                                .playAllSoundFontLayers
                        ) { _ in
                            appState.configurationDidChange()
                        }
                        Text(
                        "A SoundFont note whose key and velocity match several zones takes one voice per zone, as TinySoundFont plays it. Off uses only the first zone and fewer voices."
                        )
                        .font(.caption2)
                        .foregroundStyle(.secondary)

                        Toggle(
                        "Dynamic Voice Allocation",
                        isOn:
                            $appState.optimizer
                                .enableDynamicVoiceAllocation
                        )
                        .onChange(
                        of: appState.optimizer
                            .enableDynamicVoiceAllocation
                        ) { _ in
                        appState
                            .configurationDidChange()
                        }
                        Text(
                        "Preserves written note events at minimum channel cost. When local polyphony exceeds 8, it truncates release tails instead of dropping note-ons."
                        )
                        .font(.caption2)
                        .foregroundStyle(.secondary)

                        Stepper(
                            "Sustain Truncation: \(appState.optimizer.sustainTailTruncationThreshold)",
                            value: $appState.optimizer.sustainTailTruncationThreshold,
                            in: 1...8
                        )
                        .onChange(
                            of: appState.optimizer.sustainTailTruncationThreshold
                        ) { _ in
                            appState.configurationDidChange()
                        }

                        Toggle(
                            "Universal Pitch-Adjusted BRR",
                            isOn: $appState.optimizer.useUniversalPlaceholderBrr
                        )
                        .onChange(
                            of: appState.optimizer.useUniversalPlaceholderBrr
                        ) { _ in
                            appState.configurationDidChange()
                        }

                        Toggle(
                            "Smart Sample Trim",
                            isOn: $appState.optimizer.smartSampleTrim
                        )
                        .onChange(
                            of: appState.optimizer.smartSampleTrim
                        ) { _ in
                            appState.configurationDidChange()
                        }
                        Text("Aggressiveness")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                        Picker(
                            "Aggressiveness",
                            selection: $appState.optimizer.smartSampleTrimLevel
                        ) {
                            Text("Safe").tag(0)
                            Text("Balanced").tag(1)
                            Text("Aggressive").tag(2)
                        }
                        .labelsHidden()
                        .pickerStyle(.segmented)
                        .disabled(!appState.optimizer.smartSampleTrim)
                        .onChange(
                            of: appState.optimizer.smartSampleTrimLevel
                        ) { _ in
                            appState.configurationDidChange()
                        }
                        Text(
                            "Removes leading silence and cuts the quiet tail of one-shot samples (drums, cymbals). Loops are never changed."
                        )
                        .font(.caption2)
                        .foregroundStyle(.secondary)

                    }
                    .frame(maxWidth: .infinity, alignment: .leading)
                }

                GroupBox("Compromises") {
                    VStack(alignment: .leading, spacing: 10) {
                        Toggle(
                            "Reduce Sample Count",
                            isOn: $appState.optimizer.enableSampleCountReduction
                        )
                        .onChange(
                            of: appState.optimizer.enableSampleCountReduction
                        ) { _ in
                            appState.configurationDidChange()
                        }

                        Text(
                            "Maximum Samples: \(appState.optimizer.maxAllowedSamples)"
                        )
                        .font(.caption)
                        Slider(
                            value: Binding(
                                get: {
                                    Double(appState.optimizer.maxAllowedSamples)
                                },
                                set: {
                                    appState.optimizer.maxAllowedSamples =
                                        Int($0)
                                }
                            ),
                            in: 8...256,
                            step: 1
                        )
                        .disabled(
                            !appState.optimizer.enableSampleCountReduction
                        )
                        .onChange(
                            of: appState.optimizer.maxAllowedSamples
                        ) { _ in
                            appState.scheduleLiveRefresh()
                        }

                        Toggle(
                            "Share Similar GM Program Families",
                            isOn: $appState.optimizer
                                .shareSamplesAcrossSimilarGmPrograms
                        )
                        .disabled(
                            !appState.optimizer.enableSampleCountReduction
                        )
                        .onChange(
                            of: appState.optimizer
                                .shareSamplesAcrossSimilarGmPrograms
                        ) { _ in
                            appState.configurationDidChange()
                        }

                        Toggle(
                            "Limit New Chord Samples First",
                            isOn: $appState.optimizer
                                .disableChordBakingWhenSampleLimited
                        )
                        .disabled(
                            !appState.optimizer.enableSampleCountReduction
                        )
                        .onChange(
                            of: appState.optimizer
                                .disableChordBakingWhenSampleLimited
                        ) { _ in
                            appState.configurationDidChange()
                        }
                    }
                    .frame(maxWidth: .infinity, alignment: .leading)
                }

                GroupBox("Sequence Compression") {
                    VStack(alignment: .leading, spacing: 10) {
                        Toggle(
                            "Compress Sequence",
                            isOn: $appState.optimizer
                                .enableSequenceCompression
                        )
                        .onChange(
                            of: appState.optimizer
                                .enableSequenceCompression
                        ) { _ in
                            appState.configurationDidChange()
                        }

                        Text(
                            "Songs already fitting 8 voices intentionally keep their original raw stream in Dynamic mode. Dense/over-budget songs receive quantization and subroutine extraction, so unchanged byte counts can be normal."
                        )
                        .font(.caption2)
                        .foregroundStyle(.secondary)

                        Picker(
                            "Target PPQ",
                            selection: $appState.optimizer.targetPpq
                        ) {
                            Text("24").tag(24)
                            Text("48").tag(48)
                            Text("96").tag(96)
                        }
                        .disabled(
                            !appState.optimizer
                                .enableSequenceCompression
                        )
                        .onChange(
                            of: appState.optimizer.targetPpq
                        ) { _ in
                            appState.configurationDidChange()
                        }

                        Toggle(
                            "Subroutine Extraction",
                            isOn: $appState.optimizer
                                .extractSubroutines
                        )
                        .disabled(
                            !appState.optimizer
                                .enableSequenceCompression
                        )
                        .onChange(
                            of: appState.optimizer
                                .extractSubroutines
                        ) { _ in
                            appState.configurationDidChange()
                        }

                        Toggle(
                            "Transposed Pattern Reuse",
                            isOn: $appState.optimizer
                                .enableTransposedSubroutines
                        )
                        .disabled(
                            !appState.optimizer
                                .enableSequenceCompression ||
                            !appState.optimizer
                                .extractSubroutines
                        )
                        .onChange(
                            of: appState.optimizer
                                .enableTransposedSubroutines
                        ) { _ in
                            appState.configurationDidChange()
                        }

                        Toggle(
                            "CC / Pitch-Bend Thinning",
                            isOn: $appState.optimizer
                                .thinContinuousControllers
                        )
                        .onChange(
                            of: appState.optimizer
                                .thinContinuousControllers
                        ) { _ in
                            appState.configurationDidChange()
                        }
                    }
                    .frame(
                        maxWidth: .infinity,
                        alignment: .leading
                    )
                }

                GroupBox("Split into SPC Parts") {
                    VStack(
                        alignment: .leading,
                        spacing: 10
                    ) {
                        Toggle(
                            "Split Over-Budget Sequence",
                            isOn: $appState.optimizer
                                .splitIntoParts
                        )
                        .onChange(
                            of: appState.optimizer
                                .splitIntoParts
                        ) { _ in
                            appState
                                .configurationDidChange()
                        }

                        Stepper(
                            "Parts: \(appState.optimizer.splitPartCount)",
                            value:
                                $appState.optimizer
                                    .splitPartCount,
                            in: 1...99
                        )
                        .disabled(
                            !appState.optimizer
                                .splitIntoParts ||
                            appState.optimizer
                                .splitMode ==
                                .capacity
                        )
                        .onChange(
                            of: appState.optimizer
                                .splitPartCount
                        ) { count in
                            while appState.optimizer
                                .splitPartLengthsSeconds
                                .count < count {
                                appState.optimizer
                                    .splitPartLengthsSeconds
                                    .append(30)
                            }
                            while appState.optimizer
                                .splitPartLengthsBars
                                .count < count {
                                appState.optimizer
                                    .splitPartLengthsBars
                                    .append(16)
                            }
                            appState
                                .configurationDidChange()
                        }

                        Picker(
                            "Boundaries",
                            selection:
                                $appState.optimizer
                                    .splitMode
                        ) {
                            ForEach(
                                OptimizerConfig
                                    .SplitMode.allCases
                            ) { mode in
                                Text(mode.rawValue)
                                    .tag(mode)
                            }
                        }
                        .disabled(
                            !appState.optimizer
                                .splitIntoParts
                        )
                        .onChange(
                            of: appState.optimizer
                                .splitMode
                        ) { mode in
                            if mode == .time &&
                               appState.optimizer
                                   .splitPartLengthsSeconds
                                   .isEmpty {
                                appState.optimizer
                                    .splitPartLengthsSeconds =
                                    Array(
                                        repeating: 30,
                                        count:
                                            appState.optimizer
                                                .splitPartCount
                                    )
                            }
                            if mode == .bars &&
                               appState.optimizer
                                   .splitPartLengthsBars
                                   .isEmpty {
                                appState.optimizer
                                    .splitPartLengthsBars =
                                    Array(
                                        repeating: 16,
                                        count:
                                            appState.optimizer
                                                .splitPartCount
                                    )
                            }
                            appState
                                .configurationDidChange()
                        }

                        if appState.optimizer
                            .splitMode == .time {
                            ForEach(
                                0..<max(
                                    0,
                                    appState.optimizer
                                        .splitPartCount -
                                        1
                                ),
                                id: \.self
                            ) { index in
                                HStack {
                                    Text(
                                        "Part \(index + 1)"
                                    )
                                    TextField(
                                        "Seconds",
                                        value: Binding(
                                            get: {
                                                appState.optimizer
                                                    .splitPartLengthsSeconds
                                                    .indices
                                                    .contains(index)
                                                ? appState.optimizer
                                                    .splitPartLengthsSeconds[index]
                                                : 30
                                            },
                                            set: {
                                                while appState.optimizer
                                                    .splitPartLengthsSeconds
                                                    .count <= index {
                                                    appState.optimizer
                                                        .splitPartLengthsSeconds
                                                        .append(30)
                                                }
                                                appState.optimizer
                                                    .splitPartLengthsSeconds[index] =
                                                    max(1, $0)
                                                appState
                                                    .scheduleLiveRefresh()
                                            }
                                        ),
                                        format: .number
                                    )
                                    .frame(width: 72)
                                    Text("sec")
                                }
                            }
                            Text(
                                "Part \(appState.optimizer.splitPartCount) uses the remaining song."
                            )
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                        } else if
                            appState.optimizer
                                .splitMode == .bars {
                            ForEach(
                                0..<max(
                                    0,
                                    appState.optimizer
                                        .splitPartCount -
                                        1
                                ),
                                id: \.self
                            ) { index in
                                Stepper(
                                    "Part \(index + 1): \(appState.optimizer.splitPartLengthsBars.indices.contains(index) ? appState.optimizer.splitPartLengthsBars[index] : 16) bars",
                                    value: Binding(
                                        get: {
                                            appState.optimizer
                                                .splitPartLengthsBars
                                                .indices
                                                .contains(index)
                                            ? appState.optimizer
                                                .splitPartLengthsBars[index]
                                            : 16
                                        },
                                        set: {
                                            while appState.optimizer
                                                .splitPartLengthsBars
                                                .count <= index {
                                                appState.optimizer
                                                    .splitPartLengthsBars
                                                    .append(16)
                                            }
                                            appState.optimizer
                                                .splitPartLengthsBars[index] =
                                            max(1, $0)
                                            appState
                                                .scheduleLiveRefresh()
                                        }
                                    ),
                                    in: 1...999
                                )
                            }
                            Text(
                                "Part \(appState.optimizer.splitPartCount) uses the remaining bars."
                            )
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                        }

                        if appState.optimizer
                            .splitMode != .equal {
                            Button("Recalculate Parts") {
                                appState
                                    .configurationDidChange()
                            }
                        }
                    }
                    .frame(
                        maxWidth: .infinity,
                        alignment: .leading
                    )
                }

                GroupBox("Echo & Channel Packing") {
                    VStack(alignment: .leading, spacing: 10) {
                        Toggle(
                            "Extract Hardware Echo",
                            isOn: $appState.optimizer.extractHardwareEcho
                        )
                        .onChange(
                            of: appState.optimizer.extractHardwareEcho
                        ) { _ in
                            appState.configurationDidChange()
                        }

                        Text(
                            "Max Echo Delay: EDL \(appState.optimizer.maxEchoDelay)"
                        )
                        .font(.caption)
                        Slider(
                            value: Binding(
                                get: {
                                    Double(appState.optimizer.maxEchoDelay)
                                },
                                set: {
                                    appState.optimizer.maxEchoDelay = Int($0)
                                }
                            ),
                            in: 0...15,
                            step: 1
                        )
                        .disabled(!appState.optimizer.extractHardwareEcho)
                        .onChange(
                            of: appState.optimizer.maxEchoDelay
                        ) { _ in
                            appState.scheduleLiveRefresh()
                        }

                        Divider()

                        Toggle(
                            "Enable Hocket Channel Packing",
                            isOn: $appState.optimizer.enableHocketChannelPacking
                        )
                        .onChange(
                            of: appState.optimizer.enableHocketChannelPacking
                        ) { _ in
                            appState.configurationDidChange()
                        }

                        Text(
                            "Min Hocket Gap: \(appState.optimizer.minHocketGapMs) ms"
                        )
                        .font(.caption)
                        Slider(
                            value: Binding(
                                get: {
                                    Double(appState.optimizer.minHocketGapMs)
                                },
                                set: {
                                    appState.optimizer.minHocketGapMs = Int($0)
                                }
                            ),
                            in: 0...100,
                            step: 1
                        )
                        .disabled(
                            !appState.optimizer.enableHocketChannelPacking
                        )
                        .onChange(
                            of: appState.optimizer.minHocketGapMs
                        ) { _ in
                            appState.scheduleLiveRefresh()
                        }
                    }
                    .frame(maxWidth: .infinity, alignment: .leading)
                }
                }

                if appState.loadedSongIsTracker {
                    GroupBox("Sample Downsampling") {
                        VStack(alignment: .leading, spacing: 10) {
                            Picker(
                                "Lowest Sample Rate",
                                selection: optimizerBinding(
                                    \.trackerSampleDownsampling
                                )
                            ) {
                                ForEach(
                                    TrackerSampleDownsampling.allCases
                                ) { mode in
                                    Text(mode.label).tag(mode)
                                }
                            }
                            .help(
                                "Off keeps every sample at full rate. Lower floors let larger modules fit ARAM by storing samples at a lower rate."
                            )

                            Text(
                                "Lower rates fit larger modules into ARAM at the cost of high-frequency brightness. Maximum Fit is only used when you choose it."
                            )
                            .font(.caption2)
                            .foregroundStyle(.secondary)

                            Text(appState.sampleRateInUseText)
                                .font(.caption)
                                .foregroundStyle(.secondary)

                            Toggle(
                                "Universal Pitch-Adjusted BRR",
                                isOn: $appState.optimizer.useUniversalPlaceholderBrr
                            )
                            .onChange(
                                of: appState.optimizer.useUniversalPlaceholderBrr
                            ) { _ in
                                appState.configurationDidChange()
                            }
                        }
                        .frame(maxWidth: .infinity, alignment: .leading)
                    }

                    GroupBox("Sequence Compaction") {
                        VStack(alignment: .leading, spacing: 10) {
                            Toggle(
                                "Compress Sequence",
                                isOn: $appState.optimizer.enableSequenceCompression
                            )
                            .onChange(
                                of: appState.optimizer.enableSequenceCompression
                            ) { _ in
                                appState.configurationDidChange()
                            }

                            Picker(
                                "Target PPQ",
                                selection: $appState.optimizer.targetPpq
                            ) {
                                Text("24").tag(24)
                                Text("48").tag(48)
                                Text("96").tag(96)
                            }
                            .disabled(
                                !appState.optimizer.enableSequenceCompression
                            )
                            .onChange(
                                of: appState.optimizer.targetPpq
                            ) { _ in
                                appState.configurationDidChange()
                            }

                            Toggle(
                                "Subroutine Extraction",
                                isOn: $appState.optimizer.extractSubroutines
                            )
                            .disabled(
                                !appState.optimizer.enableSequenceCompression
                            )
                            .onChange(
                                of: appState.optimizer.extractSubroutines
                            ) { _ in
                                appState.configurationDidChange()
                            }

                            Toggle(
                                "Transposed Pattern Reuse",
                                isOn: $appState.optimizer.enableTransposedSubroutines
                            )
                            .disabled(
                                !appState.optimizer.extractSubroutines
                            )
                            .onChange(
                                of: appState.optimizer.enableTransposedSubroutines
                            ) { _ in
                                appState.configurationDidChange()
                            }
                        }
                        .frame(maxWidth: .infinity, alignment: .leading)
                    }

                    GroupBox("Voice Allocation & Echo") {
                        VStack(alignment: .leading, spacing: 10) {
                            Picker(
                                "Voice Priority",
                                selection: $appState.optimizer.voicePriorityMode
                            ) {
                                ForEach(
                                    OptimizerConfig.VoicePriorityMode.allCases
                                ) { mode in
                                    Text(mode.rawValue).tag(mode)
                                }
                            }
                            .onChange(
                                of: appState.optimizer.voicePriorityMode
                            ) { _ in
                                appState.configurationDidChange()
                            }

                            Toggle(
                                "Smart Voice Stealing",
                                isOn: $appState.optimizer.enableSmartVoiceStealing
                            )
                            .onChange(
                                of: appState.optimizer.enableSmartVoiceStealing
                            ) { _ in
                                appState.configurationDidChange()
                            }

                            Toggle(
                                "Consolidate Echo Channels",
                                isOn: optimizerBinding(\.detectEchoChannels)
                            )
                            .help(
                                "Folds a delayed, quieter copy of a channel into the channel it copies, and plays that channel through the S-DSP echo."
                            )

                            Toggle(
                                "Enable Hocket Channel Packing",
                                isOn: $appState.optimizer.enableHocketChannelPacking
                            )
                            .onChange(
                                of: appState.optimizer.enableHocketChannelPacking
                            ) { _ in
                                appState.configurationDidChange()
                            }
                        }
                        .frame(maxWidth: .infinity, alignment: .leading)
                    }
                }
                }

            }
            .padding()
        }
        .frame(width: 280)
        .background(.background)
    }
}

struct SplitPartsView: View {
    @EnvironmentObject var appState: AppState
    let analysis: Midi2SpcAnalysis

    private var allPartsFit: Bool {
        !analysis.splitParts.isEmpty &&
        analysis.splitParts.allSatisfy(\.canExportSpc)
    }

    var body: some View {
        VStack(alignment: .leading, spacing: 10) {
            HStack {
                Text("Sequence Parts")
                    .font(.headline)
                Spacer()
                Text(
                    allPartsFit
                        ? "All parts fit"
                        : "Adjust boundaries"
                )
                .font(.caption)
                .foregroundStyle(
                    allPartsFit ? .green : .orange
                )
                Button("Export Parts...") {
                    appState.exportSplitSPCs()
                }
                .disabled(!allPartsFit)
            }

            ForEach(
                analysis.splitParts,
                id: \.partIndex
            ) { part in
                HStack(spacing: 12) {
                    Text("Part \(part.partIndex)")
                        .font(.headline)
                        .frame(
                            width: 64,
                            alignment: .leading
                        )
                    VStack(
                        alignment: .leading,
                        spacing: 2
                    ) {
                        Text(
                            String(
                                format:
                                    "%.1f–%.1f sec · bars %ld–%ld",
                                part.startSeconds,
                                part.endSeconds,
                                part.startBar + 1,
                                part.endBar
                            )
                        )
                        Text(
                            "Ticks \(part.startTick)–\(part.endTick)"
                        )
                        .font(.caption2)
                        .foregroundStyle(.secondary)
                    }
                    Spacer()
                    VStack(
                        alignment: .trailing,
                        spacing: 2
                    ) {
                        Text(
                            "\(part.aramBytes) / 65,536 bytes"
                        )
                        .font(.caption.monospacedDigit())
                        .foregroundStyle(
                            part.canExportSpc
                                ? .green
                                : .red
                        )
                        Text(
                            "\(part.sampleCount) / 256 samples"
                        )
                        .font(.caption2)
                        .foregroundStyle(.secondary)
                    }
                    Image(
                        systemName:
                            part.canExportSpc
                            ? "checkmark.circle.fill"
                            : "exclamationmark.triangle.fill"
                    )
                    .foregroundStyle(
                        part.canExportSpc
                            ? .green
                            : .orange
                    )
                    VStack(spacing: 4) {
                        Button {
                            appState
                                .toggleSplitPartPreview(
                                    Int(part.partIndex)
                                )
                        } label: {
                            Label(
                                appState
                                    .isPreviewPlaying &&
                                appState
                                    .playingSplitPartIndex ==
                                    Int(part.partIndex)
                                    ? "Stop"
                                    : "Play",
                                systemImage:
                                    appState
                                        .isPreviewPlaying &&
                                    appState
                                        .playingSplitPartIndex ==
                                        Int(part.partIndex)
                                        ? "stop.fill"
                                        : "play.fill"
                            )
                        }
                        .disabled(
                            appState
                                .isPreviewLoading
                        )
                        .help(
                            part.canExportSpc
                                ? "Preview this compiled SPC part"
                                : "Preview-only adaptive sub-splits are stitched together; this part is still not exportable"
                        )
                        Button {
                            appState
                                .isolateSplitPart(
                                    part
                                )
                        } label: {
                            Label(
                                "Isolate",
                                systemImage:
                                    "macwindow.badge.plus"
                            )
                        }
                    }
                }
                .padding(10)
                .background(
                    Color.secondary.opacity(0.06),
                    in: RoundedRectangle(
                        cornerRadius: 8
                    )
                )
            }
        }
        .padding()
        .background(
            .background,
            in: RoundedRectangle(cornerRadius: 10)
        )
        .overlay(
            RoundedRectangle(cornerRadius: 10)
                .stroke(.quaternary)
        )
    }
}

struct AnalysisMainView: View {
    @EnvironmentObject var appState: AppState
    @State private var selectedChannel: Int?
    @State private var diagnosticsExpanded = false

    var body: some View {
        VStack(alignment: .leading, spacing: 0) {
            VStack(alignment: .leading, spacing: 6) {
                HStack {
                    VStack(alignment: .leading, spacing: 3) {
                        Text(appState.loadedMidiURL == nil ? "Analysis" : "\(appState.formatName) Analysis")
                            .font(.headline)
                        Text(appState.analysis?.sourcePath
                             ?? "Drop a .mid or tracker module or choose File → Load MIDI / Module")
                            .font(.caption)
                            .foregroundStyle(.secondary)
                            .lineLimit(1)
                            .truncationMode(.middle)
                    }
                    Spacer()
                    Button("Load MIDI / Module") {
                        appState.openMIDI()
                    }
                    .keyboardShortcut("o", modifiers: .command)
                    VStack(
                        alignment: .leading,
                        spacing: 4
                    ) {
                        Text("Monitor")
                            .font(.caption2)
                            .foregroundStyle(.secondary)
                        Picker(
                            "",
                            selection: Binding(
                                get: {
                                    appState
                                        .previewMonitorMode
                                },
                                set: {
                                    appState
                                        .setMonitorMode($0)
                                }
                            )
                        ) {
                            ForEach(
                                PreviewMonitorMode.allCases
                            ) { mode in
                                Text(appState.monitorTitle(for: mode))
                                    .tag(mode)
                            }
                        }
                        .labelsHidden()
                        .pickerStyle(.segmented)
                        .frame(width: 250)
                    }
                    Button(
                        appState.isPreviewLoading
                        ? "Preparing Preview…"
                        : appState.isPreviewPlaying &&
                        appState.playingTrackIndex == nil
                        ? "Stop Preview"
                        : "Play Preview"
                    ) {
                        appState.togglePreview()
                    }
                    .disabled(
                        appState.isPreviewLoading ||
                        appState.analysis == nil ||
                        (appState.previewMonitorMode ==
                            .original &&
                         !appState.loadedSongIsTracker &&
                         appState.optimizer
                             .soundFontPath.isEmpty)
                    )
                    Button(
                        appState.optimizer.splitIntoParts
                        ? "Export Parts"
                        : "Export SPC"
                    ) {
                        appState.exportSPC()
                    }
                    .disabled(
                        !(appState.analysis?.canExportSpc == true) &&
                        !(appState.optimizer.splitIntoParts &&
                          !(appState.analysis?
                              .splitParts.isEmpty ?? true) &&
                          appState.analysis?.splitParts
                            .allSatisfy(\.canExportSpc) == true)
                    )
                    .help(
                        appState.analysis?.canExportSpc == true
                            ? "Export the compiled SPC file"
                            : "Export is blocked until ARAM and sample limits are satisfied"
                    )
                }

                if let analysis = appState.analysis {
                    ValidationBanner(analysis: analysis)

                    ScrollView(.horizontal, showsIndicators: false) {
                        Text("Tracks \(analysis.trackCount) · Tempo \(String(format: "%.1f", analysis.tempoBPM)) BPM · Voices \(analysis.maxSimultaneousNotes) · Density \(String(format: "%.4f", analysis.averageVoiceDensity)) · Peak \(analysis.originalPeakPolyphony) → \(analysis.compactedPeakPolyphony) · Steals \(analysis.totalVoiceSteals) · Dropped \(analysis.droppedVoiceNotes) · Truncated \(analysis.truncatedVoiceNotes) · Note-ons \(analysis.emittedNoteOnCount) · Channels freed \(analysis.channelsFreed) · Echo EDL \(analysis.echoDelay) (\(analysis.echoAramBytes) B) · Samples \(analysis.requiredSampleCount)/256 · Sequence \(analysis.rawSequenceBytes) → \(analysis.compressedSequenceBytes) B")
                            .font(.caption.monospacedDigit())
                            .lineLimit(1)
                    }
                    AramUsageView(usage: analysis.aramUsage)
                }
            }
            .padding(12)
            .background(.background, in: RoundedRectangle(cornerRadius: 10))
            .overlay(RoundedRectangle(cornerRadius: 10).stroke(.quaternary))
            .padding(.horizontal, 18)
            .padding(.vertical, 8)
            .background(.background)
            if let analysis = appState.analysis {
                ChannelActivityView(
                    analysis: analysis,
                    selectedChannel: $selectedChannel
                )
                .padding(.horizontal, 18)
                .padding(.bottom, 8)
                .background(.background)
            }
            Divider()
            ScrollView {
                VStack(alignment: .leading, spacing: 16) {
                if let analysis = appState.analysis {
                    if appState.optimizer
                        .splitIntoParts &&
                       !analysis.splitParts.isEmpty {
                        SplitPartsView(
                            analysis: analysis
                        )
                    }
                    TrackInspectorView(analysis: analysis)
                    DrumPercussionInspector(analysis: analysis)
                    if let selectedChannel {
                        ChannelInspectorView(
                            analysis: analysis,
                            channel: selectedChannel
                        ) {
                            self.selectedChannel = nil
                        }
                    }

                    if appState.diagnosticsVisible {
                        VStack(alignment: .leading, spacing: 8) {
                            Button {
                                diagnosticsExpanded.toggle()
                            } label: {
                                HStack {
                                    Image(
                                        systemName:
                                            diagnosticsExpanded
                                            ? "chevron.down"
                                            : "chevron.right"
                                    )
                                    .font(.caption.bold())
                                    .foregroundStyle(.secondary)
                                    Text("Diagnostics")
                                        .font(.headline)
                                    Spacer()
                                    Text("\(analysis.diagnostics.count) entries")
                                        .font(.caption)
                                        .foregroundStyle(.secondary)
                                }
                                .contentShape(Rectangle())
                            }
                            .buttonStyle(.plain)

                            if diagnosticsExpanded {
                            ScrollView {
                                LazyVStack(
                                    alignment: .leading,
                                    spacing: 4
                                ) {
                                    ForEach(
                                        Array(analysis.diagnostics.enumerated()),
                                        id: \.offset
                                    ) { _, entry in
                                        Text(entry as String)
                                            .font(.system(.caption, design: .monospaced))
                                    }
                                }
                                .padding(10)
                                .frame(
                                    maxWidth: .infinity,
                                    alignment: .leading
                                )
                            }
                            .frame(height: 220)
                            .background(
                                Color(nsColor: .textBackgroundColor),
                                in: RoundedRectangle(cornerRadius: 8)
                            )
                            .overlay(
                                RoundedRectangle(cornerRadius: 8)
                                    .stroke(.quaternary)
                            )
                            }
                        }
                    }
                } else {
                    VStack(spacing: 12) {
                        Image(systemName: "music.note")
                            .font(.system(size: 42))
                            .foregroundStyle(.tertiary)
                        Text("No file loaded")
                            .font(.headline)
                        Text("Open a file or drag a .mid or tracker module onto this window.")
                            .foregroundStyle(.secondary)
                    }
                    .frame(maxWidth: .infinity, minHeight: 380)
                    .background(.quaternary, in: RoundedRectangle(cornerRadius: 12))
                }
            }
            .padding(18)
        }
        }
        .frame(maxWidth: .infinity, maxHeight: .infinity)
    }
}

struct MidiDropDelegate: DropDelegate {
    let appState: AppState

    func validateDrop(info: DropInfo) -> Bool {
        info.hasItemsConforming(to: [.fileURL])
    }

    func performDrop(info: DropInfo) -> Bool {
        guard let provider = info.itemProviders(for: [.fileURL]).first else {
            return false
        }

        provider.loadObject(ofClass: URL.self) { url, _ in
            guard let url else {
                return
            }
            let path = url.pathExtension.lowercased()
            guard supportedSongExtensions.contains(path) else {
                Task { @MainActor in
                    appState.alertMessage =
                        "Only .mid, .midi, .mod, .s3m, .xm and .it files are supported."
                }
                return
            }
            Task { @MainActor in
                appState.openMIDI(url: url)
            }
        }
        return true
    }

    func dropEntered(info: DropInfo) {
        appState.isDropTargeted = true
    }

    func dropExited(info: DropInfo) {
        appState.isDropTargeted = false
    }
}

struct ContentView: View {
    @EnvironmentObject var appState: AppState

    var body: some View {
        HStack(spacing: 0) {
            OptimizerSidebar()
            Divider()
            AnalysisMainView()
        }
        .frame(minWidth: 1180, minHeight: 680)
        .overlay(
            RoundedRectangle(cornerRadius: 10)
                .stroke(
                    appState.isDropTargeted
                        ? Color.accentColor
                        : Color.clear,
                    lineWidth: 3
                )
                .padding(2)
        )
        .onDrop(
            of: [.fileURL],
            delegate: MidiDropDelegate(appState: appState)
        )
        .alert(
            "Midi2Spc",
            isPresented: Binding(
                get: { appState.alertMessage != nil },
                set: { isPresented in
                    if !isPresented {
                        appState.alertMessage = nil
                    }
                }
            )
        ) {
            Button("OK", role: .cancel) {}
        } message: {
            Text(appState.alertMessage ?? "")
        }
    }
}

private struct ActiveProjectKey: FocusedValueKey {
    typealias Value = AppState
}

private extension FocusedValues {
    var activeProject: AppState? {
        get { self[ActiveProjectKey.self] }
        set { self[ActiveProjectKey.self] = newValue }
    }
}

struct ExportAudioSheet: View {
    @EnvironmentObject var appState: AppState
    @State private var source: AudioExportSource = .both
    @State private var format: AudioExportFormat = .wav

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            Text("Export to Audio")
                .font(.headline)
            Picker("Source", selection: $source) {
                ForEach(AudioExportSource.allCases) { option in
                    Text(option.label).tag(option)
                }
            }
            Picker("Format", selection: $format) {
                ForEach(AudioExportFormat.allCases) { option in
                    Text(option.label).tag(option)
                }
            }
            Text(
                "The original plays the module with libxmp, or the SoundFont for MIDI. The SPC option renders the converted song as the preview plays it. Both writes two files to a folder you choose."
            )
            .font(.caption)
            .foregroundStyle(.secondary)
            .fixedSize(horizontal: false, vertical: true)
            HStack {
                Spacer()
                Button("Cancel") {
                    appState.showExportAudioSheet = false
                }
                .keyboardShortcut(.cancelAction)
                Button("Export…") {
                    appState.showExportAudioSheet = false
                    appState.exportAudio(source: source, format: format)
                }
                .keyboardShortcut(.defaultAction)
                .disabled(appState.analysis == nil)
            }
        }
        .padding(20)
        .frame(width: 440)
    }
}

struct ProjectWindowView: View {
    @StateObject private var appState: AppState

    init(initialState: AppState? = nil) {
        _appState = StateObject(
            wrappedValue:
                initialState ?? AppState()
        )
    }

    var body: some View {
        ContentView()
            .environmentObject(appState)
            .sheet(isPresented: $appState.showExportAudioSheet) {
                ExportAudioSheet()
                    .environmentObject(appState)
            }
            .focusedSceneValue(
                \.activeProject,
                appState
            )
            .toolbar {
                ToolbarItemGroup(
                    placement: .navigation
                ) {
                    Picker(
                        "Preset",
                        selection: Binding(
                            get: {
                                appState.selectedPreset
                            },
                            set: {
                                appState.selectPreset($0)
                            }
                        )
                    ) {
                        ForEach(
                            OptimizerPreset.allCases
                        ) { preset in
                            Text(preset.rawValue)
                                .tag(preset)
                        }
                    }
                    .frame(width: 250)
                    Button {
                        appState.loadConfigJSON()
                    } label: {
                        Label(
                            "Load Config",
                            systemImage:
                                "square.and.arrow.down"
                        )
                    }
                    .help(
                        "Load optimizer configuration JSON"
                    )
                    Button {
                        appState.saveConfigJSON()
                    } label: {
                        Label(
                            "Save Config",
                            systemImage:
                                "square.and.arrow.up"
                        )
                    }
                    .help(
                        "Save optimizer configuration JSON"
                    )
                }
            }
    }
}

struct Midi2SpcCommands: Commands {
    @FocusedValue(
        \.activeProject
    ) private var appState: AppState?
    @Environment(
        \.openWindow
    ) private var openWindow

    var body: some Commands {
        CommandMenu("File") {
            Button("New Project") {
                openWindow(id: "midi-project")
            }
            .keyboardShortcut(
                "n",
                modifiers: .command
            )

            Divider()

            Button("Load MIDI / Module...") {
                appState?.openMIDI()
            }
            .keyboardShortcut("o", modifiers: .command)
            .disabled(appState == nil)

            Divider()

            Button("Export SPC...") {
                appState?.exportSPC()
            }
            .keyboardShortcut("e", modifiers: .command)
            .disabled(
                !(appState?.analysis?.canExportSpc == true) &&
                !((appState?.optimizer.splitIntoParts ==
                   true) &&
                  !(appState?.analysis?
                      .splitParts.isEmpty ?? true) &&
                  appState?.analysis?.splitParts
                    .allSatisfy(\.canExportSpc) == true)
            )
            .help(
                "Export requires 64 KB ARAM and at most 256 samples, per part when splitting"
            )

            Button("Export to...") {
                appState?.showExportAudioSheet = true
            }
            .disabled(appState?.analysis == nil)
            .help("Save the original and/or the SPC converted song as WAV or MP3")

            Divider()

            Button("Save Config JSON...") {
                appState?.saveConfigJSON()
            }
            .disabled(appState == nil)
            Button("Load Config JSON...") {
                appState?.loadConfigJSON()
            }
            .disabled(appState == nil)

            Divider()

            Button(
                "Disable All Optimizations"
            ) {
                appState?
                    .disableAllOptimizations()
            }
            .disabled(appState == nil)

            Button("Reset All Settings") {
                appState?.resetAllSettings()
            }
            .disabled(appState == nil)
        }

        CommandMenu("View") {
            Button("Toggle Diagnostics") {
                appState?.toggleDiagnostics()
            }
            .keyboardShortcut("d", modifiers: [.command, .shift])
            .disabled(appState == nil)
        }

        CommandGroup(after: .help) {
            Button("Show Session Log") {
                SessionLog.shared.revealInFinder()
            }
        }
    }
}

@main
struct Midi2SpcApp: App {
    init() {
        _ = SessionLog.shared
    }

    var body: some Scene {
        WindowGroup(
            "Midi2Spc",
            id: "midi-project"
        ) {
            ProjectWindowView()
        }
        .windowStyle(.titleBar)
        .windowToolbarStyle(.unified)
        .commands {
            Midi2SpcCommands()
        }

        Window(
            "SoundFont Converter",
            id: "soundfont-converter"
        ) {
            SoundFontConverterView()
        }
        .windowResizability(.contentSize)
    }
}

// Converts a SoundFont's samples to BRR ahead of time, into a cache that
// SPC exports reuse. The conversion runs on every core.
@MainActor
final class SoundFontConverterModel: ObservableObject {
    @Published var fontPath = ""
    @Published var melodicRate = 32000
    @Published var percussionRate = 32000
    @Published var velocityLevels = 3
    @Published var workers = 0
    @Published var overwrite = false
    @Published var isRunning = false
    @Published var progress = 0.0
    @Published var status = ""
    @Published var cachedEntries = 0
    @Published var cachedBytes: UInt64 = 0

    static var cacheRoot: URL {
        FileManager.default.urls(
            for: .applicationSupportDirectory,
            in: .userDomainMask
        )[0]
        .appendingPathComponent(
            "Midi2Spc/SoundFontCache",
            isDirectory: true
        )
    }

    func loadDefaultFont() {
        if fontPath.isEmpty {
            fontPath = UserDefaults.standard.string(
                forKey: "Midi2Spc.soundFontPath"
            ) ?? ""
        }
        refreshCacheStatus()
    }

    func chooseFont() {
        let panel = NSOpenPanel()
        panel.allowsMultipleSelection = false
        panel.canChooseDirectories = false
        panel.allowedContentTypes = [
            UTType(filenameExtension: "sf2")!,
            UTType(filenameExtension: "sf3")!
        ]
        NSApp.activate(ignoringOtherApps: true)
        guard panel.runModal() == .OK, let url = panel.url else {
            return
        }
        fontPath = url.path
        refreshCacheStatus()
    }

    func refreshCacheStatus() {
        guard !fontPath.isEmpty else {
            status = "Choose a SoundFont to convert."
            cachedEntries = 0
            cachedBytes = 0
            return
        }
        let path = fontPath
        let root = Self.cacheRoot.path
        Task.detached {
            let entries = Midi2SpcBridge
                .cachedEntryCountForSoundFont(
                    atPath: path,
                    cacheRoot: root
                )
            let bytes = Midi2SpcBridge
                .cachedBytesForSoundFont(
                    atPath: path,
                    cacheRoot: root
                )
            await MainActor.run {
                guard self.fontPath == path else {
                    return
                }
                self.cachedEntries = entries
                self.cachedBytes = bytes
                self.status = entries > 0
                    ? "\(entries) converted samples cached (\(bytes / 1_048_576) MB)."
                    : "Not converted yet."
            }
        }
    }

    func start() {
        guard !isRunning, !fontPath.isEmpty else {
            return
        }
        isRunning = true
        progress = 0
        status = "Converting…"
        let options = Midi2SpcSoundFontConverterOptions()
        options.melodicRateCap = melodicRate
        options.percussionRateCap = percussionRate
        options.velocityLevels = velocityLevels
        options.workers = workers
        options.overwrite = overwrite
        let path = fontPath
        let root = Self.cacheRoot.path
        SessionLog.shared.log(
            "soundfont",
            "batch conversion start: \(path) (\(SessionLog.sizeText(atPath: path))), melodic \(melodicRate) Hz, percussion \(percussionRate) Hz, velocity levels \(velocityLevels), workers \(workers == 0 ? "all" : String(workers)), overwrite \(overwrite)"
        )
        Task.detached { [weak self] in
            do {
                let result = try Midi2SpcBridge
                    .convertSoundFont(
                        atPath: path,
                        cacheRoot: root,
                        options: options,
                        progress: { done, total in
                            Task { @MainActor in
                                self?.progress = total > 0
                                    ? Double(done) / Double(total)
                                    : 0
                            }
                        }
                    )
                await MainActor.run {
                    self?.finish(result)
                }
            } catch {
                await MainActor.run {
                    self?.fail(error)
                }
            }
        }
    }

    func cancel() {
        SessionLog.shared.log(
            "soundfont",
            "batch conversion cancel requested"
        )
        Midi2SpcBridge.cancelSoundFontConversion()
        status = "Cancelling after the samples in progress…"
    }

    private func finish(
        _ result: Midi2SpcSoundFontConversionResult
    ) {
        isRunning = false
        progress = result.cancelled ? progress : 1
        SessionLog.shared.log(
            "soundfont",
            "batch conversion \(result.cancelled ? "cancelled" : "finished"): \(result.entries) rows, \(result.written) written, \(result.reused) reused, \(result.bytes) bytes, \(String(format: "%.1f", result.seconds)) s"
        )
        status = String(
            format: "%@ %ld samples: %ld written, %ld reused, %.1f MB in %.0f s.",
            result.cancelled ? "Stopped with" : "Converted",
            result.entries,
            result.written,
            result.reused,
            Double(result.bytes) / 1_048_576,
            result.seconds
        )
        refreshCacheStatus()
    }

    private func fail(_ error: Error) {
        isRunning = false
        SessionLog.shared.log(
            "soundfont",
            "batch conversion failed: \(error.localizedDescription)"
        )
        status = "Conversion failed: \(error.localizedDescription)"
    }
}

struct SoundFontConverterView: View {
    @StateObject private var model = SoundFontConverterModel()

    var body: some View {
        VStack(alignment: .leading, spacing: 14) {
            GroupBox("SoundFont") {
                VStack(alignment: .leading, spacing: 6) {
                    Text(
                        model.fontPath.isEmpty
                            ? "No SoundFont selected"
                            : URL(fileURLWithPath: model.fontPath)
                                .lastPathComponent
                    )
                    .font(.headline)
                    .lineLimit(1)
                    .truncationMode(.middle)
                    Button("Choose SoundFont…") {
                        model.chooseFont()
                    }
                    .disabled(model.isRunning)
                }
                .frame(maxWidth: .infinity, alignment: .leading)
            }

            GroupBox("Optimize the conversion") {
                VStack(alignment: .leading, spacing: 8) {
                    Picker(
                        "Melodic sample rate cap",
                        selection: $model.melodicRate
                    ) {
                        Text("16 kHz (smallest)").tag(16000)
                        Text("22 kHz").tag(22050)
                        Text("32 kHz (best)").tag(32000)
                    }
                    Picker(
                        "Percussion sample rate cap",
                        selection: $model.percussionRate
                    ) {
                        Text("16 kHz (smallest)").tag(16000)
                        Text("22 kHz").tag(22050)
                        Text("32 kHz (best)").tag(32000)
                    }
                    Picker(
                        "Velocity levels sampled",
                        selection: $model.velocityLevels
                    ) {
                        Text("3 (fast)").tag(3)
                        Text("8 (finds every velocity layer)").tag(8)
                    }
                    Stepper(
                        "Threads: \(model.workers == 0 ? "all cores" : "\(model.workers)")",
                        value: $model.workers,
                        in: 0...16
                    )
                    Toggle(
                        "Re-convert samples already cached",
                        isOn: $model.overwrite
                    )
                    Text(
                        "Every sample the font can play is converted at every rate a song can ask for. Songs then reuse these entries instead of encoding again."
                    )
                    .font(.caption2)
                    .foregroundStyle(.secondary)
                }
                .frame(maxWidth: .infinity, alignment: .leading)
            }

            HStack {
                Button("Convert") {
                    model.start()
                }
                .keyboardShortcut(.defaultAction)
                .disabled(model.isRunning || model.fontPath.isEmpty)
                Button("Cancel") {
                    model.cancel()
                }
                .disabled(!model.isRunning)
            }

            ProgressView(value: model.progress)
                .opacity(model.isRunning || model.progress > 0 ? 1 : 0.3)
            Text(model.status)
                .font(.caption)
                .foregroundStyle(.secondary)
                .fixedSize(horizontal: false, vertical: true)
        }
        .padding(20)
        .frame(width: 480)
        .onAppear {
            model.loadDefaultFont()
        }
    }
}

