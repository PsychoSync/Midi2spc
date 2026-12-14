#pragma once

#import <Foundation/Foundation.h>

NS_ASSUME_NONNULL_BEGIN

@interface Midi2SpcTrackEffect : NSObject
@property(nonatomic, readonly) NSInteger effectId;
@property(nonatomic, copy, readonly) NSString *name;
@property(nonatomic, readonly) NSInteger eventCount;
@end

@interface Midi2SpcTrackSummary : NSObject
@property(nonatomic, readonly) NSInteger trackIndex;
@property(nonatomic, copy, readonly) NSString *name;
@property(nonatomic, readonly) NSInteger noteCount;
@property(nonatomic, readonly) NSInteger representativeMidiNote;
@property(nonatomic, copy, readonly) NSString *midiChannels;
@property(nonatomic, copy, readonly) NSString *gmInstrumentName;
@property(nonatomic, readonly) BOOL enabled;
@property(nonatomic, readonly) BOOL isDrumTrack;
@property(nonatomic, copy, readonly) NSString *drumDetectionReason;
@property(nonatomic, copy, readonly) NSString *assignedSamplePath;
@property(nonatomic, readonly) BOOL hasPitchBend;
@property(nonatomic, readonly) BOOL hasSustain;
@property(nonatomic, readonly) NSInteger controllerEventCount;
@property(nonatomic, readonly) BOOL canAssignTrackSample;
// Notes on this track that play the S-DSP noise generator instead of BRR.
@property(nonatomic, readonly) NSInteger hardwareNoiseNoteCount;
@property(nonatomic, readonly) NSInteger mergedIntoTrackIndex;
@property(nonatomic, copy, readonly) NSArray<Midi2SpcTrackEffect *> *effects;
// SoundFont sample for the track's melodic notes; empty without a SoundFont.
@property(nonatomic, copy, readonly) NSString *soundFontPresetName;
@property(nonatomic, readonly) NSInteger soundFontSampleCount;
@property(nonatomic, readonly) NSInteger soundFontSampleBytes;
// YES when every sample is in the SoundFont cache or needs no encode.
@property(nonatomic, readonly) BOOL soundFontCached;
@property(nonatomic, readonly) NSInteger soundFontRootNote;
@property(nonatomic, readonly) NSInteger soundFontSampleRate;
@property(nonatomic, readonly) NSInteger soundFontSampleIndex;
@property(nonatomic, copy, readonly) NSString *soundFontSampleName;
@property(nonatomic, readonly) BOOL soundFontLoops;
// Loop points in frames of the longest sample; -1 when it does not loop.
@property(nonatomic, readonly) NSInteger soundFontLoopStart;
@property(nonatomic, readonly) NSInteger soundFontLoopEnd;
// 160 peaks (0...1) of the longest sample; empty without a sample.
@property(nonatomic, copy, readonly) NSArray<NSNumber *> *soundFontWaveform;
@end

@interface Midi2SpcBundledSample : NSObject
@property(nonatomic, copy, readonly) NSString *relativePath;
@property(nonatomic, copy, readonly) NSString *displayName;
@property(nonatomic, copy, readonly) NSArray<NSString *> *categories;
@property(nonatomic, readonly) NSInteger byteCount;
@property(nonatomic, readonly) NSInteger rootPitch;
@end

@interface Midi2SpcDrumPieceUsage : NSObject
@property(nonatomic, readonly) NSInteger noteNumber;
@property(nonatomic, copy, readonly) NSString *name;
@property(nonatomic, copy, readonly) NSString *category;
@property(nonatomic, readonly) NSInteger hitCount;
@property(nonatomic, readonly) NSInteger projectedBrrBytes;
@property(nonatomic, copy, readonly) NSString *assignedSamplePath;
// SoundFont sample for this drum piece; empty without a SoundFont.
@property(nonatomic, copy, readonly) NSString *soundFontPresetName;
@property(nonatomic, readonly) NSInteger soundFontSampleCount;
@property(nonatomic, readonly) NSInteger soundFontSampleBytes;
// YES when every sample is in the SoundFont cache or needs no encode.
@property(nonatomic, readonly) BOOL soundFontCached;
@property(nonatomic, readonly) NSInteger soundFontRootNote;
@property(nonatomic, readonly) NSInteger soundFontSampleRate;
@property(nonatomic, readonly) NSInteger soundFontSampleIndex;
@property(nonatomic, copy, readonly) NSString *soundFontSampleName;
@property(nonatomic, readonly) BOOL soundFontLoops;
// Loop points in frames of the sample; -1 when it does not loop.
@property(nonatomic, readonly) NSInteger soundFontLoopStart;
@property(nonatomic, readonly) NSInteger soundFontLoopEnd;
// 160 peaks (0...1) of the sample; empty without a sample.
@property(nonatomic, copy, readonly) NSArray<NSNumber *> *soundFontWaveform;
@end

@interface Midi2SpcBakedDrumCombo : NSObject
@property(nonatomic, copy, readonly) NSArray<NSString *> *notes;
@property(nonatomic, copy, readonly) NSArray<NSNumber *> *gainsDb;
@property(nonatomic, readonly) NSInteger hitCount;
@property(nonatomic, readonly) NSInteger voicesSaved;
@property(nonatomic, readonly) NSInteger brrBytes;
@end

@interface Midi2SpcAramUsage : NSObject
@property(nonatomic, readonly) NSInteger capacity;
@property(nonatomic, readonly) NSInteger used;
@property(nonatomic, readonly) NSInteger remaining;
@property(nonatomic, readonly) NSInteger overflow;
@property(nonatomic, readonly) NSInteger driverBytes;
@property(nonatomic, readonly) NSInteger echoBytes;
@property(nonatomic, readonly) NSInteger directoryBytes;
@property(nonatomic, readonly) NSInteger sequenceBytes;
@property(nonatomic, readonly) NSInteger brrPoolBytes;
@end

@interface Midi2SpcChannelEvent : NSObject
@property(nonatomic, readonly) NSInteger channel;
@property(nonatomic, readonly) NSInteger trackIndex;
@property(nonatomic, readonly) NSInteger startTick;
@property(nonatomic, readonly) NSInteger durationTicks;
@property(nonatomic, readonly) NSInteger pitch;
@property(nonatomic, readonly) NSInteger srcn;
@property(nonatomic, readonly) NSInteger bakedSampleId;
@property(nonatomic, readonly) BOOL voiceSteal;
@end

@interface Midi2SpcOptimizerConfig : NSObject
@property(nonatomic) BOOL disableMelodicNotes;
@property(nonatomic) BOOL disablePercussionNotes;
@property(nonatomic) BOOL removeEmptyTracks;
@property(nonatomic) BOOL enableSampleMerging;
@property(nonatomic) NSInteger chordTickTolerance;
@property(nonatomic) NSInteger minChordOccurrences;
@property(nonatomic) BOOL allowPitchShiftedChordReuse;
@property(nonatomic) NSInteger defaultMergedSampleBytes;
@property(nonatomic) NSInteger voicePriorityMode;
@property(nonatomic) BOOL enableSmartVoiceStealing;
@property(nonatomic) BOOL dropInnerChordTonesFirst;
@property(nonatomic) BOOL useAllAvailableVoices;
// Each SoundFont layer of a note takes its own voice.
@property(nonatomic) BOOL playAllSoundFontLayers;
// Analysis only: compile with every optional optimization off to test
// whether the song fits ARAM as-is.
@property(nonatomic) BOOL barebonesProbe;
@property(nonatomic) BOOL enableDynamicVoiceAllocation;
@property(nonatomic) NSInteger sustainTailTruncationThreshold;
@property(nonatomic) BOOL extractHardwareEcho;
@property(nonatomic) NSInteger maxEchoDelay;
@property(nonatomic) BOOL enableHocketChannelPacking;
@property(nonatomic) NSInteger minHocketGapMs;
// Trims leading silence and the decaying tail of one-shot samples. Off by
// default. Loops are never trimmed.
@property(nonatomic) BOOL smartSampleTrim;
// Trim level when smartSampleTrim is on: 0 Safe, 1 Balanced, 2 Aggressive.
@property(nonatomic) NSInteger smartSampleTrimLevel;
@property(nonatomic) BOOL useUniversalPlaceholderBrr;
@property(nonatomic) BOOL enableSampleCountReduction;
@property(nonatomic) NSInteger maxAllowedSamples;
@property(nonatomic) BOOL shareSamplesAcrossSimilarGmPrograms;
@property(nonatomic) BOOL disableChordBakingWhenSampleLimited;
@property(nonatomic, copy) NSArray<NSNumber *> *disabledTrackIndices;
@property(nonatomic) BOOL enableParallelConversion;
@property(nonatomic) NSInteger maxWorkerThreads;
@property(nonatomic, copy) NSArray<NSNumber *> *mutedDrumNotes;
@property(nonatomic, copy) NSArray<NSNumber *> *forcedDrumTrackIndices;
@property(nonatomic, copy) NSArray<NSNumber *> *forcedMelodicTrackIndices;
@property(nonatomic, copy) NSDictionary<NSString *, NSString *> *trackSampleAssignments;
@property(nonatomic) BOOL enableSequenceCompression;
@property(nonatomic) NSInteger targetPpq;
@property(nonatomic) BOOL extractSubroutines;
@property(nonatomic) BOOL enableTransposedSubroutines;
@property(nonatomic) BOOL thinContinuousControllers;
@property(nonatomic) BOOL autoAssignBundledSamples;
@property(nonatomic) BOOL proceduralFallback;
@property(nonatomic) BOOL enableDynamicSampleOctaves;
@property(nonatomic, copy) NSDictionary<NSString *, NSNumber *> *trackOctaveOffsets;
@property(nonatomic, copy) NSDictionary<NSString *, NSNumber *> *drumOctaveOffsets;
// Highest stored sample rate (Hz) per track index (melodic samples) and per
// MIDI drum note. Absent means native. Only lowering applies.
@property(nonatomic, copy) NSDictionary<NSNumber *, NSNumber *> *trackSampleRateCaps;
@property(nonatomic, copy) NSDictionary<NSNumber *, NSNumber *> *drumSampleRateCaps;
@property(nonatomic, copy) NSString *soundFontPath;
@property(nonatomic) BOOL useSoundFontForSpc;
// Converted SoundFont samples are read from here. Empty turns the cache off.
@property(nonatomic, copy) NSString *soundFontCacheDirectory;
@property(nonatomic) NSInteger soundFontMelodicSampleRate;
@property(nonatomic) NSInteger soundFontPercussionSampleRate;
@property(nonatomic) BOOL splitIntoParts;
@property(nonatomic) NSInteger splitPartCount;
@property(nonatomic) NSInteger splitMode;
@property(nonatomic, copy) NSArray<NSNumber *> *splitPartLengthsSeconds;
@property(nonatomic, copy) NSArray<NSNumber *> *splitPartLengthsBars;
@property(nonatomic, copy) NSDictionary<NSString *, NSNumber *> *mergedTrackTargets;
@property(nonatomic, copy) NSDictionary<NSString *, NSString *> *drumSampleAssignments;
@property(nonatomic) BOOL detectEchoChannels;
// Tracker songs: the lowest rate a sample may be downsampled to. 0 Off (full
// rate), 1 High (16 kHz), 2 Balanced (8 kHz, the default), 3 Compact (6 kHz),
// 4 Maximum (4 kHz).
@property(nonatomic) NSInteger trackerSampleDownsampling;
@property(nonatomic) BOOL enableDrumBaking;
@property(nonatomic) NSUInteger drumBakeBudgetBytes;
@property(nonatomic) NSInteger drumBakeMinHits;
@property(nonatomic) NSInteger drumBakeWindowTicks;
@property(nonatomic) double drumBakeDbStep;
@property(nonatomic) NSInteger drumBakeSampleRate;
@property(nonatomic, copy) NSDictionary<NSString *, NSArray<NSNumber *> *> *disabledTrackEffects;
@property(nonatomic) NSInteger isolatedPartStartTick;
@property(nonatomic) NSInteger isolatedPartEndTick;
+ (instancetype)defaultConfig;
@end

@interface Midi2SpcSplitPart : NSObject
@property(nonatomic, readonly) NSInteger partIndex;
@property(nonatomic, readonly) NSInteger startTick;
@property(nonatomic, readonly) NSInteger endTick;
@property(nonatomic, readonly) double startSeconds;
@property(nonatomic, readonly) double endSeconds;
@property(nonatomic, readonly) NSInteger startBar;
@property(nonatomic, readonly) NSInteger endBar;
@property(nonatomic, readonly) NSInteger aramBytes;
@property(nonatomic, readonly) NSInteger sampleCount;
@property(nonatomic, readonly) BOOL canExportSpc;
@property(nonatomic, copy, readonly) NSArray<NSString *> *blockerReasons;
@end

@interface Midi2SpcTempoPoint : NSObject
@property(nonatomic, readonly) NSInteger tick;
@property(nonatomic, readonly) double bpm;
@end

@interface Midi2SpcTimeSignaturePoint : NSObject
@property(nonatomic, readonly) NSInteger tick;
@property(nonatomic, readonly) NSInteger numerator;
@property(nonatomic, readonly) NSInteger denominator;
@end

@interface Midi2SpcAnalysis : NSObject
@property(nonatomic, copy, readonly) NSString *sourcePath;
@property(nonatomic, readonly) NSInteger ticksPerQuarterNote;
@property(nonatomic, readonly) NSInteger durationTicks;
@property(nonatomic, readonly) NSInteger trackCount;
@property(nonatomic, readonly) NSInteger noteCount;
@property(nonatomic, readonly) NSInteger tempoEventCount;
@property(nonatomic, readonly) NSInteger timeSignatureCount;
@property(nonatomic, readonly) NSInteger sustainSpanCount;
@property(nonatomic, readonly) NSInteger maxSimultaneousNotes;
@property(nonatomic, readonly) double averageVoiceDensity;
@property(nonatomic, readonly) NSInteger originalPeakPolyphony;
@property(nonatomic, readonly) NSInteger compactedPeakPolyphony;
@property(nonatomic, readonly) NSInteger totalVoiceSteals;
@property(nonatomic, readonly) NSInteger droppedVoiceNotes;
@property(nonatomic, readonly) NSInteger truncatedVoiceNotes;
@property(nonatomic, readonly) NSInteger emittedNoteOnCount;
@property(nonatomic, readonly) NSInteger echoDelay;
@property(nonatomic, readonly) NSInteger echoFeedback;
@property(nonatomic, readonly) NSInteger echoVolumeLeft;
@property(nonatomic, readonly) NSInteger echoVolumeRight;
@property(nonatomic, readonly) NSInteger echoAramBytes;
@property(nonatomic, readonly) NSInteger echoNotesRemoved;
@property(nonatomic, readonly) NSInteger channelsFreed;
@property(nonatomic, readonly) double tempoBPM;
// Length of the song in seconds, following every tempo change.
@property(nonatomic, readonly) double durationSeconds;
// Tempo changes and time signatures in tick order, for the S-DSP ruler and playhead.
@property(nonatomic, copy, readonly) NSArray<Midi2SpcTempoPoint *> *tempoMap;
@property(nonatomic, copy, readonly) NSArray<Midi2SpcTimeSignaturePoint *> *timeSignatureMap;
@property(nonatomic, copy, readonly) NSArray<Midi2SpcTrackSummary *> *tracks;
@property(nonatomic, strong, readonly) Midi2SpcAramUsage *aramUsage;
@property(nonatomic, copy, readonly) NSArray<NSString *> *diagnostics;
@property(nonatomic, copy, readonly) NSArray<Midi2SpcChannelEvent *> *channelEvents;
@property(nonatomic, readonly) NSInteger requiredSampleCount;
@property(nonatomic, readonly) BOOL exceedsAramBudget;
@property(nonatomic, readonly) BOOL exceedsMaxSampleCount;
@property(nonatomic, readonly) BOOL canExportSpc;
@property(nonatomic, copy, readonly) NSArray<NSString *> *validationWarnings;
@property(nonatomic, copy, readonly) NSArray<NSString *> *blockerReasons;
@property(nonatomic, copy, readonly) NSArray<Midi2SpcDrumPieceUsage *> *drumKit;
@property(nonatomic, copy, readonly) NSArray<Midi2SpcBundledSample *> *bundledSamples;
@property(nonatomic, copy, readonly) NSArray<Midi2SpcBakedDrumCombo *> *bakedDrumCombos;
@property(nonatomic, readonly) NSInteger bakedDrumBytes;
@property(nonatomic, readonly) NSInteger drumTriggersSaved;
@property(nonatomic, readonly) NSInteger rawSequenceBytes;
@property(nonatomic, readonly) NSInteger compressedSequenceBytes;
@property(nonatomic, readonly) NSInteger sequenceSubroutines;
@property(nonatomic, readonly) NSInteger sequenceLoops;
@property(nonatomic, copy, readonly) NSString *soundFontPath;
@property(nonatomic, copy, readonly) NSString *soundFontName;
@property(nonatomic, readonly) NSInteger soundFontPresetCount;
@property(nonatomic, copy, readonly) NSArray<Midi2SpcSplitPart *> *splitParts;
// Sample rates, in Hz, of the stored sample entries the conversion uses.
@property(nonatomic, copy, readonly) NSArray<NSNumber *> *storedSampleRates;
@end

// The compiled segments of a song's SPC preview, built once per analysis.
@interface Midi2SpcLiveProgram : NSObject
// Song length in 32 kHz frames.
@property(nonatomic, readonly) NSInteger totalFrames;
@end

// A real-time SPC preview from a frame. Renders on a background thread, so voice mutes take effect
// without restarting the song.
@interface Midi2SpcLivePlayback : NSObject
- (nullable instancetype)initWithProgram:(Midi2SpcLiveProgram *)program
                             startFrame:(NSInteger)startFrame
                            mutedVoices:(NSInteger)mutedVoices;
// Starts the background renderer and waits briefly for audio to be ready.
- (void)start;
- (void)stop;
// Silences the S-DSP voices in the mask (bit n mutes voice n). Thread-safe.
- (void)setMutedVoices:(NSInteger)mutedVoices;
// For the audio thread: fills left and right with the next frames, or silence if rendering is behind.
- (void)renderLeft:(float *)left right:(float *)right frames:(NSInteger)frames;
// Song frame at the audio output.
@property(nonatomic, readonly) NSInteger positionFrames;
@property(nonatomic, readonly) BOOL finished;
@end

@interface Midi2SpcBridge : NSObject
+ (nullable Midi2SpcLiveProgram *)prepareLivePreviewFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                                            error:
        (NSError **)error;
+ (nullable Midi2SpcAnalysis *)analyzeMIDIAtPath:(NSString *)path
                                           error:(NSError **)error;
+ (nullable Midi2SpcAnalysis *)analyzeMIDIAtPath:(NSString *)path
                                  optimizerConfig:
                                      (Midi2SpcOptimizerConfig *)optimizerConfig
                                           error:(NSError **)error;
+ (BOOL)exportSPCToURL:(NSURL *)url
          fromAnalysis:(Midi2SpcAnalysis *)analysis
                 error:(NSError **)error;
+ (nullable NSData *)renderPreviewFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                error:(NSError **)error;
// Renders the preview with the S-DSP voices in the mask silenced (bit n mutes voice n).
+ (nullable NSData *)renderPreviewFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                   mutedVoices:(NSInteger)mutedVoices
                                         error:(NSError **)error;
+ (nullable NSData *)renderOriginalPreviewFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                       trackIndex:
        (nullable NSNumber *)trackIndex
                                            error:
        (NSError **)error;
+ (nullable NSData *)renderOriginalTrackerFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                                 error:
        (NSError **)error;
+ (BOOL)writeAudioToURL:(NSURL *)url
                    pcm:(NSData *)pcm
                 format:(NSString *)format
                  error:(NSError **)error;
+ (BOOL)mp3EncoderAvailable;
+ (nullable NSData *)renderMidiNotePreviewFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                           trackIndex:
        (NSInteger)trackIndex
                                             midiNote:
        (NSInteger)midiNote
                                                error:
        (NSError **)error;
+ (nullable NSData *)renderBrrNotePreviewFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                         samplePath:
        (NSString *)samplePath
                                           midiNote:
        (NSInteger)midiNote
                                         percussion:
        (BOOL)percussion
                                       octaveOffset:
        (NSInteger)octaveOffset
                                              error:
        (NSError **)error;
+ (nullable NSData *)renderSoundFontRowNotePreviewFromAnalysis:(Midi2SpcAnalysis *)analysis rowKey:(NSString *)rowKey midiNote:(NSInteger)midiNote;
+ (nullable NSData *)renderSplitPreviewFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                            partIndex:
        (NSInteger)partIndex
                                                error:
        (NSError **)error;
+ (NSArray<NSString *> *)mergeWarningsForAnalysis:
        (Midi2SpcAnalysis *)analysis
                                      trackIndices:
        (NSArray<NSNumber *> *)trackIndices;
+ (nullable NSArray<NSURL *> *)exportSplitSPCsToDirectory:
        (NSURL *)directory
                                             fromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                                     error:
        (NSError **)error;
+ (void)resetEngineState;
// The procedural synth's GM programs: gm, name, wave, echo, vibratoHz and releaseGain (-1 for none).
+ (NSArray<NSDictionary<NSString *, id> *> *)proceduralPrograms;
@end

@interface Midi2SpcSoundFontConverterOptions : NSObject
@property(nonatomic) NSInteger melodicRateCap;
@property(nonatomic) NSInteger percussionRateCap;
@property(nonatomic) NSInteger velocityLevels;
@property(nonatomic) NSInteger workers;
@property(nonatomic) BOOL overwrite;
@end

@interface Midi2SpcSoundFontConversionResult : NSObject
@property(nonatomic, copy, readonly) NSString *cacheDirectory;
@property(nonatomic, readonly) NSInteger entries;
@property(nonatomic, readonly) NSInteger written;
@property(nonatomic, readonly) NSInteger reused;
@property(nonatomic, readonly) unsigned long long bytes;
@property(nonatomic, readonly) double seconds;
@property(nonatomic, readonly) BOOL cancelled;
@end

// Result of converting one song's SoundFont samples into the cache.
@interface Midi2SpcSoundFontSongConversionResult : NSObject
@property(nonatomic, readonly) NSInteger entriesConverted;
// Samples the cache already had, or that need no encode (hardware noise).
@property(nonatomic, readonly) NSInteger entriesAlreadyCached;
@property(nonatomic, readonly) unsigned long long bytesWritten;
@property(nonatomic, readonly) BOOL cancelled;
@property(nonatomic, readonly) double seconds;
@end

@interface Midi2SpcBridge (SoundFontConverter)
// Converts every sample the font can play into the cache under cacheRoot.
// progress is called from worker threads, so hop to the main thread in it.
+ (nullable Midi2SpcSoundFontConversionResult *)
    convertSoundFontAtPath:(NSString *)path
                 cacheRoot:(NSString *)cacheRoot
                   options:(Midi2SpcSoundFontConverterOptions *)options
                  progress:(void (^)(NSInteger done, NSInteger total))progress
                     error:(NSError **)error;
// Encodes the SoundFont samples this song's export would use, storing each in
// the cache so a later export reuses it. rowProgress receives keys "track:<n>"
// and "drum:<midiNote>" with done/total for that row, from worker threads.
// Stops after the samples in flight when cancelSoundFontConversion is called.
+ (nullable Midi2SpcSoundFontSongConversionResult *)
    convertSongSoundFontSamplesForPath:(NSString *)midiPath
                       optimizerConfig:(Midi2SpcOptimizerConfig *)config
                             cacheRoot:(NSString *)cacheRoot
                           rowProgress:(void (^)(NSString *rowKey, double fraction))progress
                                 error:(NSError **)error;
// Stops a running conversion after the jobs in flight.
+ (void)cancelSoundFontConversion;
+ (NSInteger)cachedEntryCountForSoundFontAtPath:(NSString *)path
                                      cacheRoot:(NSString *)cacheRoot;
+ (unsigned long long)cachedBytesForSoundFontAtPath:(NSString *)path
                                          cacheRoot:(NSString *)cacheRoot;
@end

// The source sample a SoundFont row plays, written for BRRPreview.
@interface Midi2SpcExchangeSample : NSObject
@property(nonatomic, readonly) NSInteger sampleRate;
@property(nonatomic, readonly) NSInteger rootKey;
// Loop start in frames of the written file, or -1 when the zone doesn't loop.
@property(nonatomic, readonly) NSInteger loopStart;
@property(nonatomic, readonly) NSInteger frameCount;
@end

@interface Midi2SpcBridge (SamplePeaks)
// Peaks, 0...1, of a BRR or WAV sample file, one per bucket, for drawing the sample's waveform.
+ (nullable NSArray<NSNumber *> *)waveformPeaksForSamplePath:(NSString *)path
                                                       count:(NSInteger)count;
@end

@interface Midi2SpcBridge (BRRPreviewExchange)
// Writes the PCM of the first SoundFont zone that a track's or drum's note plays, as 16-bit mono WAV
// at the zone's own sample rate. rowKey is "track:<index>" or "drum:<midi note>".
+ (nullable Midi2SpcExchangeSample *)
    writeSoundFontSampleForRowKey:(NSString *)rowKey
                         analysis:(Midi2SpcAnalysis *)analysis
                        toWAVPath:(NSString *)path
                            error:(NSError **)error;
// The base pitch (root key) a BRR sample plays at, as the compiler reads it.
+ (NSInteger)brrRootPitchForPath:(NSString *)path error:(NSError **)error;
@end

@interface Midi2SpcBridge (SoundFontSamples)
// One entry per preset that has samples: bank, program, name, and samples. Each
// sample has index, name, rootKey, frames, sampleRate and loops.
+ (nullable NSArray<NSDictionary *> *)soundFontPresetCatalogForPath:(NSString *)soundFontPath
                                                              error:(NSError **)error;
// Estimated pitch of a sample in Hz, or nil when it is unpitched.
+ (nullable NSNumber *)soundFontSampleFrequencyHzForPath:(NSString *)soundFontPath
                                             sampleIndex:(NSInteger)sampleIndex;
// The same dictionary shape as a catalog sample, or nil for an unknown index.
+ (nullable NSDictionary *)soundFontSampleInfoForPath:(NSString *)soundFontPath
                                          sampleIndex:(NSInteger)sampleIndex;
@end


NS_ASSUME_NONNULL_END
