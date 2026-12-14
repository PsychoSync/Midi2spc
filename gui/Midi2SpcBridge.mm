#import "Midi2SpcBridge.h"

#include "midi2spc/AudioExport.h"
#include "midi2spc/OriginalRender.h"
#include "midi2spc/SongIR.h"
#include "midi2spc/SongLoader.h"
#include "midi2spc/TrackerCompile.h"
#include "midi2spc/Compiler.h"
#include "midi2spc/DrumBaker.h"
#include "midi2spc/SoundFontBank.h"
#include "midi2spc/SoundFontCache.h"
#include "midi2spc/PreviewSegments.h"
#include "midi2spc/SongSplitter.h"
#include "midi2spc/SDspModel.h"
#include "midi2spc/BrrCodec.h"
#include "midi2spc/ProceduralSynth.h"

#include "spc.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <memory>
#include <thread>
#include <system_error>
#include <cmath>
#include <map>
#include <memory>
#include <optional>
#include <mutex>
#include <set>
#include <unordered_map>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

std::mutex previewRegistryMutex;
std::unordered_map<
    std::uintptr_t,
    midi2spc::OptimizerConfig
> previewOptimizerRegistry;
// The parsed song and full-compile config of each analysis, so export and
// preview can build the SPC image on demand.
std::unordered_map<
    std::uintptr_t,
    std::shared_ptr<const midi2spc::SongIR>
> previewSongRegistry;

// State of a song's SoundFont conversion, shared with the analysis run that
// performs it.
struct SongConversionRun {
    std::string cacheRoot;
    midi2spc::SoundFontConversionHooks hooks;
    midi2spc::SpcCompilationResult spc;
};

// Loads an analysis's song with the config that analysis was run with, so the
// track indices match. An analysis with no registered config loads with the
// default config.
midi2spc::SongIR loadSongForAnalysis(Midi2SpcAnalysis *analysis) {
    midi2spc::OptimizerConfig config;
    {
        std::lock_guard lock(previewRegistryMutex);
        const auto found = previewOptimizerRegistry.find(
            reinterpret_cast<std::uintptr_t>((__bridge void *)analysis)
        );
        if (found != previewOptimizerRegistry.end()) {
            config = found->second;
        }
    }
    return midi2spc::loadSongAsSongIR(analysis.sourcePath.UTF8String, config);
}

std::shared_ptr<const midi2spc::SampleBank> bundledSampleBank() {
    static const std::shared_ptr<const midi2spc::SampleBank> bank = [] {
        auto loaded =
            std::make_shared<midi2spc::SampleBank>();
        NSString *resourceRoot =
            [[NSBundle mainBundle] resourcePath];
        NSString *sampleRoot =
            [resourceRoot
                stringByAppendingPathComponent:@"BRR_samples_pack"];
        loaded->loadAddmusicKPack(
            sampleRoot.UTF8String
        );
        return std::static_pointer_cast<
            const midi2spc::SampleBank
        >(loaded);
    }();
    return bank;
}

NSString *drumCategoryName(midi2spc::DrumCategory category) {
    switch (category) {
        case midi2spc::DrumCategory::Kick:
            return @"Kick / Bass Drum";
        case midi2spc::DrumCategory::Snare:
            return @"Snare";
        case midi2spc::DrumCategory::HiHat:
            return @"Hi-Hat";
        case midi2spc::DrumCategory::Tom:
            return @"Toms";
        case midi2spc::DrumCategory::Cymbal:
            return @"Cymbals";
        case midi2spc::DrumCategory::AuxPercussion:
            return @"Aux Percussion";
        case midi2spc::DrumCategory::Other:
            return @"Other";
    }
    return @"Other";
}

std::vector<short> renderSpcImage(
    const std::vector<std::uint8_t>& data,
    double durationSeconds,
    std::uint8_t mutedVoices = 0
) {
    SNES_SPC *emulator = spc_new();
    if (emulator == nullptr) {
        throw std::runtime_error(
            "Unable to allocate the SPC preview emulator"
        );
    }
    const char *loadError =
        spc_load_spc(
            emulator,
            data.data(),
            static_cast<long>(data.size())
        );
    if (loadError != nullptr) {
        const std::string message =
            loadError;
        spc_delete(emulator);
        throw std::runtime_error(message);
    }
    spc_clear_echo(emulator);
    // Muted S-DSP voices are silenced in the output; the rest of the song plays as written.
    if (mutedVoices != 0) {
        spc_mute_voices(emulator, mutedVoices);
    }
    const int sampleCount =
        static_cast<int>(
            std::ceil(
                std::max(
                    0.02,
                    durationSeconds
                ) *
                static_cast<double>(
                    spc_sample_rate
                )
            )
        ) * 2;
    std::vector<short> pcm(
        static_cast<std::size_t>(
            sampleCount
        )
    );
    const char *playError =
        spc_play(
            emulator,
            sampleCount,
            pcm.data()
        );
    spc_delete(emulator);
    if (playError != nullptr) {
        throw std::runtime_error(
            playError
        );
    }
    return pcm;
}

double sourceTickSeconds(
    const midi2spc::SongIR& song,
    std::int64_t tick
) {
    double seconds = 0.0;
    std::int64_t previousTick = 0;
    double bpm = 120.0;
    for (const midi2spc::TempoEvent& tempo :
         song.tempo_events) {
        const std::int64_t end =
            std::min(tick, tempo.tick);
        if (end > previousTick) {
            seconds +=
                static_cast<double>(
                    end - previousTick
                ) * 60.0 /
                (bpm *
                 std::max(
                     1,
                     song
                         .ticks_per_quarter_note
                 ));
            previousTick = end;
        }
        if (tempo.tick > tick) {
            break;
        }
        if (tempo.bpm > 0.0) {
            bpm = tempo.bpm;
        }
    }
    if (tick > previousTick) {
        seconds +=
            static_cast<double>(
                tick - previousTick
            ) * 60.0 /
            (bpm *
             std::max(
                 1,
                 song.ticks_per_quarter_note
             ));
    }
    return seconds;
}

// A live SPC preview. The offline preview renders the song to a buffer. The live one runs the same
// segments in real time: a background thread renders into a short ring that the audio callback drains,
// so a voice mask change reaches the emulator without restarting playback.
namespace {

constexpr std::size_t kLiveRingFrames = 4'800;  // 150 ms at 32 kHz
constexpr std::size_t kLiveChunkFrames = 256;

struct LiveSegment {
    std::vector<std::uint8_t> spc;
    bool silent = false;
    std::int64_t startFrame = 0;  // song frame where this segment's output begins
    std::int64_t frames = 0;      // output frames
    std::int64_t skipFrames = 0;  // frames the emulator runs before the output begins
};

struct LiveProgram {
    std::vector<LiveSegment> segments;
    std::int64_t totalFrames = 0;
};

class LivePlayer {
public:
    LivePlayer(
        std::shared_ptr<const LiveProgram> program,
        std::int64_t startFrame,
        int mask
    )
        : program_(std::move(program)),
          mask_(mask),
          startFrame_(startFrame),
          songPos_(startFrame),
          ring_(kLiveRingFrames * 2, 0.0f) {
        emulator_ = spc_new();
    }

    ~LivePlayer() {
        stop();
        if (emulator_ != nullptr) {
            spc_delete(emulator_);
        }
    }

    // Starts rendering and waits, up to two seconds, until the ring is half full.
    void start() {
        if (emulator_ == nullptr || program_->totalFrames <= startFrame_) {
            producerDone_.store(true);
            return;
        }
        running_.store(true);
        producer_ = std::thread([this] { produceLoop(); });
        const auto deadline =
            std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (writeCount_.load() - readCount_.load() < kLiveRingFrames / 2 &&
               !producerDone_.load() &&
               std::chrono::steady_clock::now() < deadline) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }

    void stop() {
        running_.store(false);
        if (producer_.joinable()) {
            producer_.join();
        }
    }

    void setMask(int mask) {
        mask_.store(mask);
    }

    // Audio thread: copies rendered frames, or silence when the producer is behind.
    void render(float* left, float* right, std::size_t frames) {
        const std::size_t read = readCount_.load(std::memory_order_relaxed);
        const std::size_t write = writeCount_.load(std::memory_order_acquire);
        const std::size_t count = std::min(write - read, frames);
        for (std::size_t index = 0; index < count; ++index) {
            const std::size_t slot = (read + index) % kLiveRingFrames;
            left[index] = ring_[2 * slot];
            right[index] = ring_[2 * slot + 1];
        }
        for (std::size_t index = count; index < frames; ++index) {
            left[index] = 0.0f;
            right[index] = 0.0f;
        }
        readCount_.store(read + count, std::memory_order_release);
        delivered_.fetch_add(static_cast<std::int64_t>(count));
    }

    std::int64_t position() const {
        return startFrame_ + delivered_.load();
    }

    bool finished() const {
        return producerDone_.load() &&
               writeCount_.load() == readCount_.load();
    }

private:
    void produceLoop() {
        std::vector<float> left(kLiveChunkFrames);
        std::vector<float> right(kLiveChunkFrames);
        while (running_.load() && songPos_ < program_->totalFrames) {
            const std::size_t write = writeCount_.load(std::memory_order_relaxed);
            const std::size_t read = readCount_.load(std::memory_order_acquire);
            if (kLiveRingFrames - (write - read) < kLiveChunkFrames) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1));
                continue;
            }
            const std::size_t count = fill(left, right);
            if (count == 0) {
                break;
            }
            for (std::size_t index = 0; index < count; ++index) {
                const std::size_t slot = (write + index) % kLiveRingFrames;
                ring_[2 * slot] = left[index];
                ring_[2 * slot + 1] = right[index];
            }
            writeCount_.store(write + count, std::memory_order_release);
        }
        producerDone_.store(true);
    }

    // Producer thread: renders up to kLiveChunkFrames frames of the song from songPos_.
    std::size_t fill(std::vector<float>& left, std::vector<float>& right) {
        const auto& segments = program_->segments;
        std::size_t done = 0;
        std::array<short, kLiveChunkFrames * 2> pcm{};
        while (done < kLiveChunkFrames && songPos_ < program_->totalFrames) {
            while (current_ < segments.size() &&
                   songPos_ >= segments[current_].startFrame +
                                   segments[current_].frames) {
                ++current_;
                loaded_ = false;
            }
            if (current_ >= segments.size()) {
                break;
            }
            if (!loaded_) {
                load(current_);
            }
            const LiveSegment& segment = segments[current_];
            const std::int64_t end = segment.startFrame + segment.frames;
            const std::size_t take = std::min<std::size_t>(
                kLiveChunkFrames - done,
                static_cast<std::size_t>(end - songPos_)
            );
            if (!segment.silent && emulatorReady_) {
                applyMask();
                if (spc_play(emulator_, static_cast<int>(take * 2), pcm.data()) == nullptr) {
                    for (std::size_t index = 0; index < take; ++index) {
                        left[done + index] = static_cast<float>(pcm[2 * index]) / 32'768.0f;
                        right[done + index] = static_cast<float>(pcm[2 * index + 1]) / 32'768.0f;
                    }
                } else {
                    for (std::size_t index = 0; index < take; ++index) {
                        left[done + index] = 0.0f;
                        right[done + index] = 0.0f;
                    }
                }
            } else {
                for (std::size_t index = 0; index < take; ++index) {
                    left[done + index] = 0.0f;
                    right[done + index] = 0.0f;
                }
            }
            songPos_ += static_cast<std::int64_t>(take);
            done += take;
        }
        return done;
    }

    // Loads a segment and runs its emulator to songPos_, so the output starts exactly there.
    void load(std::size_t index) {
        loaded_ = true;
        emulatorReady_ = false;
        const LiveSegment& segment = program_->segments[index];
        if (segment.silent || emulator_ == nullptr) {
            return;
        }
        if (spc_load_spc(
                emulator_,
                segment.spc.data(),
                static_cast<long>(segment.spc.size())
            ) != nullptr) {
            return;
        }
        spc_clear_echo(emulator_);
        emulatorReady_ = true;
        appliedMask_ = -1;
        std::int64_t skip = segment.skipFrames + (songPos_ - segment.startFrame);
        constexpr std::int64_t kSkipChunk = 1 << 22;
        while (skip > 0) {
            const auto chunk = static_cast<int>(std::min(skip, kSkipChunk));
            spc_skip(emulator_, chunk * 2);
            skip -= chunk;
        }
    }

    void applyMask() {
        const int mask = mask_.load();
        if (mask != appliedMask_) {
            spc_mute_voices(emulator_, mask);
            appliedMask_ = mask;
        }
    }

    std::shared_ptr<const LiveProgram> program_;
    SNES_SPC* emulator_ = nullptr;
    std::thread producer_;
    std::atomic<bool> running_{false};
    std::atomic<bool> producerDone_{false};
    std::atomic<int> mask_{0};
    std::int64_t startFrame_ = 0;
    // Producer-only state.
    std::int64_t songPos_ = 0;
    std::size_t current_ = 0;
    bool loaded_ = false;
    bool emulatorReady_ = false;
    int appliedMask_ = -1;
    // Shared with the audio thread through the ring.
    std::vector<float> ring_;
    std::atomic<std::size_t> writeCount_{0};
    std::atomic<std::size_t> readCount_{0};
    std::atomic<std::int64_t> delivered_{0};
};

} // namespace
} // namespace

@implementation Midi2SpcLiveProgram {
    std::shared_ptr<const LiveProgram> _program;
}

- (instancetype)initWithProgram:(std::shared_ptr<const LiveProgram>)program {
    self = [super init];
    if (self != nil) {
        _program = std::move(program);
    }
    return self;
}

- (NSInteger)totalFrames {
    return _program ? static_cast<NSInteger>(_program->totalFrames) : 0;
}

- (std::shared_ptr<const LiveProgram>)program {
    return _program;
}

@end

@implementation Midi2SpcLivePlayback {
    std::unique_ptr<LivePlayer> _player;
}

- (nullable instancetype)initWithProgram:(Midi2SpcLiveProgram *)program
                             startFrame:(NSInteger)startFrame
                            mutedVoices:(NSInteger)mutedVoices {
    self = [super init];
    if (self == nil || program == nil) {
        return nil;
    }
    _player = std::make_unique<LivePlayer>(
        program.program,
        static_cast<std::int64_t>(std::max<NSInteger>(0, startFrame)),
        static_cast<int>(mutedVoices)
    );
    return self;
}

- (void)start {
    if (_player) {
        _player->start();
    }
}

- (void)stop {
    if (_player) {
        _player->stop();
    }
}

- (void)setMutedVoices:(NSInteger)mutedVoices {
    if (_player) {
        _player->setMask(static_cast<int>(mutedVoices));
    }
}

- (void)renderLeft:(float *)left right:(float *)right frames:(NSInteger)frames {
    if (_player && frames > 0) {
        _player->render(left, right, static_cast<std::size_t>(frames));
    }
}

- (NSInteger)positionFrames {
    return _player ? static_cast<NSInteger>(_player->position()) : 0;
}

- (BOOL)finished {
    return _player ? _player->finished() : YES;
}

@end

namespace {

void appendAdaptivePreview(
    const midi2spc::SongIR& song,
    std::int64_t startTick,
    std::int64_t endTick,
    const midi2spc::OptimizerConfig& config,
    std::vector<short>& pcm,
    std::size_t& segmentCount,
    std::uint8_t mutedVoices = 0
) {
    // The core compiles the range, lowering samples and splitting where a piece
    // does not fit ARAM. Each piece is rendered at its own length.
    const std::vector<midi2spc::PreviewSegment> segments =
        midi2spc::compilePreviewSegments(
            song,
            startTick,
            endTick,
            config,
            bundledSampleBank()
        );
    for (const midi2spc::PreviewSegment& segment : segments) {
        const double duration =
            std::max(
                0.02,
                segment.renderEndSeconds -
                    segment.renderStartSeconds
            );
        // Keep only the segment's own window; the margins overlap the
        // neighbouring segments.
        const midi2spc::PreviewKeepWindow keep =
            midi2spc::previewKeepWindow(segment, 32'000);
        if (segment.silent) {
            pcm.insert(pcm.end(), 2 * keep.frames, static_cast<short>(0));
            ++segmentCount;
            continue;
        }
        const std::vector<short> rendered =
            renderSpcImage(segment.spc, duration, mutedVoices);
        const std::size_t frames = rendered.size() / 2;
        const std::size_t from = std::min(keep.offsetFrames, frames);
        const std::size_t count = std::min(keep.frames, frames - from);
        pcm.insert(
            pcm.end(),
            rendered.begin() + static_cast<std::ptrdiff_t>(2 * from),
            rendered.begin() + static_cast<std::ptrdiff_t>(2 * (from + count))
        );
        ++segmentCount;
    }
}


} // namespace

@interface Midi2SpcTrackEffect ()
@property(nonatomic) NSInteger effectId;
@property(nonatomic, copy) NSString *name;
@property(nonatomic) NSInteger eventCount;
@end

@implementation Midi2SpcTrackEffect
@end

@interface Midi2SpcTrackSummary ()
@property(nonatomic) NSInteger trackIndex;
@property(nonatomic, copy) NSString *name;
@property(nonatomic) NSInteger noteCount;
@property(nonatomic) NSInteger representativeMidiNote;
@property(nonatomic, copy) NSString *midiChannels;
@property(nonatomic, copy) NSString *gmInstrumentName;
@property(nonatomic) BOOL enabled;
@property(nonatomic) BOOL isDrumTrack;
@property(nonatomic, copy) NSString *drumDetectionReason;
@property(nonatomic, copy) NSString *assignedSamplePath;
@property(nonatomic) BOOL hasPitchBend;
@property(nonatomic) BOOL hasSustain;
@property(nonatomic) NSInteger controllerEventCount;
@property(nonatomic) BOOL canAssignTrackSample;
@property(nonatomic) NSInteger hardwareNoiseNoteCount;
@property(nonatomic) NSInteger mergedIntoTrackIndex;
@property(nonatomic, copy) NSArray<Midi2SpcTrackEffect *> *effects;
@property(nonatomic, copy) NSString *soundFontPresetName;
@property(nonatomic) NSInteger soundFontSampleCount;
@property(nonatomic) NSInteger soundFontSampleBytes;
@property(nonatomic) BOOL soundFontCached;
@property(nonatomic) NSInteger soundFontRootNote;
@property(nonatomic) NSInteger soundFontSampleRate;
@property(nonatomic) NSInteger soundFontSampleIndex;
@property(nonatomic, copy) NSString *soundFontSampleName;
@property(nonatomic) BOOL soundFontLoops;
@property(nonatomic) NSInteger soundFontLoopStart;
@property(nonatomic) NSInteger soundFontLoopEnd;
@property(nonatomic, copy) NSArray<NSNumber *> *soundFontWaveform;
@end

@implementation Midi2SpcTrackSummary
@end

@interface Midi2SpcBundledSample ()
@property(nonatomic, copy) NSString *relativePath;
@property(nonatomic, copy) NSString *displayName;
@property(nonatomic, copy) NSArray<NSString *> *categories;
@property(nonatomic) NSInteger byteCount;
@property(nonatomic) NSInteger rootPitch;
@end

@implementation Midi2SpcBundledSample
@end

@interface Midi2SpcDrumPieceUsage ()
@property(nonatomic) NSInteger noteNumber;
@property(nonatomic, copy) NSString *name;
@property(nonatomic, copy) NSString *category;
@property(nonatomic) NSInteger hitCount;
@property(nonatomic) NSInteger projectedBrrBytes;
@property(nonatomic, copy) NSString *assignedSamplePath;
@property(nonatomic, copy) NSString *soundFontPresetName;
@property(nonatomic) NSInteger soundFontSampleCount;
@property(nonatomic) NSInteger soundFontSampleBytes;
@property(nonatomic) BOOL soundFontCached;
@property(nonatomic) NSInteger soundFontRootNote;
@property(nonatomic) NSInteger soundFontSampleRate;
@property(nonatomic) NSInteger soundFontSampleIndex;
@property(nonatomic, copy) NSString *soundFontSampleName;
@property(nonatomic) BOOL soundFontLoops;
@property(nonatomic) NSInteger soundFontLoopStart;
@property(nonatomic) NSInteger soundFontLoopEnd;
@property(nonatomic, copy) NSArray<NSNumber *> *soundFontWaveform;
@end

@implementation Midi2SpcDrumPieceUsage
@end

@interface Midi2SpcBakedDrumCombo ()
@property(nonatomic, copy) NSArray<NSString *> *notes;
@property(nonatomic, copy) NSArray<NSNumber *> *gainsDb;
@property(nonatomic) NSInteger hitCount;
@property(nonatomic) NSInteger voicesSaved;
@property(nonatomic) NSInteger brrBytes;
@end

@implementation Midi2SpcBakedDrumCombo
@end

@interface Midi2SpcAramUsage ()
@property(nonatomic) NSInteger capacity;
@property(nonatomic) NSInteger used;
@property(nonatomic) NSInteger remaining;
@property(nonatomic) NSInteger overflow;
@property(nonatomic) NSInteger driverBytes;
@property(nonatomic) NSInteger echoBytes;
@property(nonatomic) NSInteger directoryBytes;
@property(nonatomic) NSInteger sequenceBytes;
@property(nonatomic) NSInteger brrPoolBytes;
@end

@implementation Midi2SpcAramUsage
@end

@interface Midi2SpcTempoPoint ()
@property(nonatomic) NSInteger tick;
@property(nonatomic) double bpm;
@end

@implementation Midi2SpcTempoPoint
@end

@interface Midi2SpcTimeSignaturePoint ()
@property(nonatomic) NSInteger tick;
@property(nonatomic) NSInteger numerator;
@property(nonatomic) NSInteger denominator;
@end

@implementation Midi2SpcTimeSignaturePoint
@end

@interface Midi2SpcChannelEvent ()
@property(nonatomic) NSInteger channel;
@property(nonatomic) NSInteger trackIndex;
@property(nonatomic) NSInteger startTick;
@property(nonatomic) NSInteger durationTicks;
@property(nonatomic) NSInteger pitch;
@property(nonatomic) NSInteger srcn;
@property(nonatomic) NSInteger bakedSampleId;
@property(nonatomic) BOOL voiceSteal;
@end

@implementation Midi2SpcChannelEvent
@end

@interface Midi2SpcOptimizerConfig ()
@end

@implementation Midi2SpcOptimizerConfig
+ (instancetype)defaultConfig {
    Midi2SpcOptimizerConfig *config =
        [[Midi2SpcOptimizerConfig alloc] init];
    config.removeEmptyTracks = YES;
    config.enableSampleMerging = YES;
    config.chordTickTolerance = 10;
    config.minChordOccurrences = 3;
    config.allowPitchShiftedChordReuse = YES;
    config.defaultMergedSampleBytes = 2048;
    config.voicePriorityMode = 0;
    config.enableSmartVoiceStealing = YES;
    config.dropInnerChordTonesFirst = YES;
    config.useAllAvailableVoices = NO;
    config.playAllSoundFontLayers = YES;
    config.enableDynamicVoiceAllocation = YES;
    config.sustainTailTruncationThreshold = 6;
    config.extractHardwareEcho = YES;
    config.maxEchoDelay = 15;
    config.enableHocketChannelPacking = YES;
    config.minHocketGapMs = 15;
    config.smartSampleTrim = NO;
    config.smartSampleTrimLevel = 0;
    config.useUniversalPlaceholderBrr = NO;
    config.enableSampleCountReduction = NO;
    config.maxAllowedSamples = 64;
    config.shareSamplesAcrossSimilarGmPrograms = YES;
    config.disableChordBakingWhenSampleLimited = YES;
    config.disabledTrackIndices = @[];
    config.enableParallelConversion = YES;
    config.maxWorkerThreads = 0;
    config.mutedDrumNotes = @[];
    config.forcedDrumTrackIndices = @[];
    config.forcedMelodicTrackIndices = @[];
    config.trackSampleAssignments = @{};
    config.enableSequenceCompression = YES;
    config.targetPpq = 48;
    config.extractSubroutines = YES;
    config.enableTransposedSubroutines = YES;
    config.thinContinuousControllers = YES;
    config.autoAssignBundledSamples = NO;
    config.proceduralFallback = NO;
    config.enableDynamicSampleOctaves = NO;
    config.trackOctaveOffsets = @{};
    config.drumOctaveOffsets = @{};
    config.trackSampleRateCaps = @{};
    config.drumSampleRateCaps = @{};
    config.soundFontPath = @"";
    config.useSoundFontForSpc = NO;
    config.soundFontCacheDirectory = @"";
    config.soundFontMelodicSampleRate = 32'000;
    config.soundFontPercussionSampleRate = 32'000;
    config.splitIntoParts = NO;
    config.splitPartCount = 2;
    config.splitMode = 3;
    config.splitPartLengthsSeconds = @[];
    config.splitPartLengthsBars = @[];
    config.mergedTrackTargets = @{};
    config.drumSampleAssignments = @{};
    config.enableDrumBaking = NO;
    config.drumBakeBudgetBytes = 16'384;
    config.drumBakeMinHits = 5;
    config.drumBakeWindowTicks = 15;
    config.drumBakeDbStep = 2.5;
    config.drumBakeSampleRate = 16'000;
    config.detectEchoChannels = NO;
    config.trackerSampleDownsampling = 2;
    config.disabledTrackEffects = @{};
    config.isolatedPartStartTick = -1;
    config.isolatedPartEndTick = -1;
    return config;
}
@end

@interface Midi2SpcSplitPart ()
@property(nonatomic) NSInteger partIndex;
@property(nonatomic) NSInteger startTick;
@property(nonatomic) NSInteger endTick;
@property(nonatomic) double startSeconds;
@property(nonatomic) double endSeconds;
@property(nonatomic) NSInteger startBar;
@property(nonatomic) NSInteger endBar;
@property(nonatomic) NSInteger aramBytes;
@property(nonatomic) NSInteger sampleCount;
@property(nonatomic) BOOL canExportSpc;
@property(nonatomic, copy) NSArray<NSString *> *blockerReasons;
@property(nonatomic, copy) NSData *compiledSpcData;
@end

@implementation Midi2SpcSplitPart
@end

@interface Midi2SpcAnalysis ()
@property(nonatomic, copy) NSString *sourcePath;
@property(nonatomic) NSInteger ticksPerQuarterNote;
@property(nonatomic) NSInteger durationTicks;
@property(nonatomic) NSInteger trackCount;
@property(nonatomic) NSInteger noteCount;
@property(nonatomic) NSInteger tempoEventCount;
@property(nonatomic) NSInteger timeSignatureCount;
@property(nonatomic) NSInteger sustainSpanCount;
@property(nonatomic) NSInteger maxSimultaneousNotes;
@property(nonatomic) double averageVoiceDensity;
@property(nonatomic) NSInteger originalPeakPolyphony;
@property(nonatomic) NSInteger compactedPeakPolyphony;
@property(nonatomic) NSInteger totalVoiceSteals;
@property(nonatomic) NSInteger droppedVoiceNotes;
@property(nonatomic) NSInteger truncatedVoiceNotes;
@property(nonatomic) NSInteger emittedNoteOnCount;
@property(nonatomic) NSInteger echoDelay;
@property(nonatomic) NSInteger echoFeedback;
@property(nonatomic) NSInteger echoVolumeLeft;
@property(nonatomic) NSInteger echoVolumeRight;
@property(nonatomic) NSInteger echoAramBytes;
@property(nonatomic) NSInteger echoNotesRemoved;
@property(nonatomic) NSInteger channelsFreed;
@property(nonatomic) double tempoBPM;
@property(nonatomic) double durationSeconds;
@property(nonatomic, copy) NSArray<Midi2SpcTempoPoint *> *tempoMap;
@property(nonatomic, copy) NSArray<Midi2SpcTimeSignaturePoint *> *timeSignatureMap;
@property(nonatomic, copy) NSArray<Midi2SpcTrackSummary *> *tracks;
@property(nonatomic, strong) Midi2SpcAramUsage *aramUsage;
@property(nonatomic, copy) NSArray<NSString *> *diagnostics;
@property(nonatomic, copy) NSData *compiledSpcData;
@property(nonatomic, copy) NSArray<Midi2SpcChannelEvent *> *channelEvents;
@property(nonatomic) NSInteger requiredSampleCount;
@property(nonatomic) BOOL exceedsAramBudget;
@property(nonatomic) BOOL exceedsMaxSampleCount;
@property(nonatomic) BOOL canExportSpc;
@property(nonatomic, copy) NSArray<NSString *> *validationWarnings;
@property(nonatomic, copy) NSArray<NSString *> *blockerReasons;
@property(nonatomic, copy) NSArray<Midi2SpcDrumPieceUsage *> *drumKit;
@property(nonatomic, copy) NSArray<Midi2SpcBundledSample *> *bundledSamples;
@property(nonatomic, copy) NSArray<Midi2SpcBakedDrumCombo *> *bakedDrumCombos;
@property(nonatomic) NSInteger bakedDrumBytes;
@property(nonatomic) NSInteger drumTriggersSaved;
@property(nonatomic) NSInteger rawSequenceBytes;
@property(nonatomic) NSInteger compressedSequenceBytes;
@property(nonatomic) NSInteger sequenceSubroutines;
@property(nonatomic) NSInteger sequenceLoops;
@property(nonatomic, copy) NSString *soundFontPath;
@property(nonatomic, copy) NSString *soundFontName;
@property(nonatomic) NSInteger soundFontPresetCount;
@property(nonatomic, copy) NSArray<Midi2SpcSplitPart *> *splitParts;
@property(nonatomic, copy) NSArray<NSNumber *> *storedSampleRates;
@property(nonatomic, copy) NSArray<NSNumber *> *previewDisabledTrackIndices;
@property(nonatomic, copy) NSArray<NSNumber *> *previewMutedDrumNotes;
@property(nonatomic) BOOL previewDisableMelodicNotes;
@property(nonatomic) BOOL previewDisablePercussionNotes;
@property(nonatomic, copy) NSArray<NSNumber *> *previewForcedDrumTrackIndices;
@property(nonatomic, copy) NSArray<NSNumber *> *previewForcedMelodicTrackIndices;
@property(nonatomic, copy) NSDictionary<NSString *, NSArray<NSNumber *> *> *previewDisabledTrackEffects;
// Set for a deferred analysis: the SPC image is built on first export or preview.
@property(nonatomic) BOOL spcDataDeferred;
@end

@implementation Midi2SpcAnalysis
- (void)dealloc {
    std::lock_guard lock(previewRegistryMutex);
    const auto key = reinterpret_cast<std::uintptr_t>((__bridge void*)self);
    previewOptimizerRegistry.erase(key);
    previewSongRegistry.erase(key);
}
@end

namespace {

// Bridge values for one row of the SoundFont sample table. A null row (no
// SoundFont sample) gets the empty values.
NSArray<NSNumber *> *soundFontWaveformArray(
    const midi2spc::SoundFontRowInfo *row
) {
    NSMutableArray<NSNumber *> *values = [[NSMutableArray alloc] init];
    if (row != nullptr) {
        for (const float peak : row->waveform) {
            [values addObject:@(peak)];
        }
    }
    return values;
}

void applySoundFontRow(
    Midi2SpcTrackSummary *target,
    const midi2spc::SoundFontRowInfo *row
) {
    target.soundFontSampleIndex = row != nullptr ? row->sampleIndex : -1;
    target.soundFontSampleName = row != nullptr
        ? [[NSString alloc] initWithUTF8String:row->sampleName.c_str()]
        : @"";
    target.soundFontPresetName = row != nullptr
        ? [[NSString alloc] initWithUTF8String:row->presetName.c_str()]
        : @"";
    target.soundFontSampleCount = row != nullptr
        ? static_cast<NSInteger>(row->plan.sampleGroups.size())
        : 0;
    target.soundFontSampleBytes = row != nullptr
        ? static_cast<NSInteger>(row->sampleBytes)
        : 0;
    target.soundFontCached = row != nullptr ? row->cached : NO;
    target.soundFontRootNote = row != nullptr ? row->rootNote : 0;
    target.soundFontSampleRate = row != nullptr ? row->sampleRate : 0;
    target.soundFontLoops = row != nullptr ? row->loops : NO;
    target.soundFontLoopStart = row != nullptr ? row->loopStart : -1;
    target.soundFontLoopEnd = row != nullptr ? row->loopEnd : -1;
    target.soundFontWaveform = soundFontWaveformArray(row);
}

void applySoundFontRow(
    Midi2SpcDrumPieceUsage *target,
    const midi2spc::SoundFontRowInfo *row
) {
    target.soundFontSampleIndex = row != nullptr ? row->sampleIndex : -1;
    target.soundFontSampleName = row != nullptr
        ? [[NSString alloc] initWithUTF8String:row->sampleName.c_str()]
        : @"";
    target.soundFontPresetName = row != nullptr
        ? [[NSString alloc] initWithUTF8String:row->presetName.c_str()]
        : @"";
    target.soundFontSampleCount = row != nullptr
        ? static_cast<NSInteger>(row->plan.sampleGroups.size())
        : 0;
    target.soundFontSampleBytes = row != nullptr
        ? static_cast<NSInteger>(row->sampleBytes)
        : 0;
    target.soundFontCached = row != nullptr ? row->cached : NO;
    target.soundFontRootNote = row != nullptr ? row->rootNote : 0;
    target.soundFontSampleRate = row != nullptr ? row->sampleRate : 0;
    target.soundFontLoops = row != nullptr ? row->loops : NO;
    target.soundFontLoopStart = row != nullptr ? row->loopStart : -1;
    target.soundFontLoopEnd = row != nullptr ? row->loopEnd : -1;
    target.soundFontWaveform = soundFontWaveformArray(row);
}

} // namespace

@interface Midi2SpcBridge ()
// conversionRun is a SongConversionRun, or null for an ordinary analysis.
+ (nullable Midi2SpcAnalysis *)analyzeMIDIAtPath:(NSString *)path
                                  optimizerConfig:
                                      (Midi2SpcOptimizerConfig *)optimizerConfig
                                       conversion:(void *)conversionRun
                                            error:(NSError **)error;
// Builds the SPC image of a deferred analysis, once, for export or preview.
+ (void)completeSpcDataForAnalysis:(Midi2SpcAnalysis *)analysis;
@end

@implementation Midi2SpcBridge

+ (nullable Midi2SpcAnalysis *)analyzeMIDIAtPath:(NSString *)path
                                           error:(NSError **)error {
    return [self analyzeMIDIAtPath:path
                    optimizerConfig:[Midi2SpcOptimizerConfig defaultConfig]
                             error:error];
}

+ (nullable Midi2SpcAnalysis *)analyzeMIDIAtPath:(NSString *)path
                                  optimizerConfig:
                                      (Midi2SpcOptimizerConfig *)optimizerConfig
                                           error:(NSError **)error {
    return [self analyzeMIDIAtPath:path
                    optimizerConfig:optimizerConfig
                         conversion:nullptr
                              error:error];
}

+ (nullable Midi2SpcAnalysis *)analyzeMIDIAtPath:(NSString *)path
                                  optimizerConfig:
                                      (Midi2SpcOptimizerConfig *)optimizerConfig
                                       conversion:(void *)conversionRun
                                            error:(NSError **)error {
    auto *run = static_cast<SongConversionRun *>(conversionRun);
    const bool converting = run != nullptr;
    try {
        const std::string filePath =
            path == nil ? std::string{} : path.UTF8String;
        if (filePath.empty()) {
            throw std::invalid_argument("MIDI file path is empty");
        }

        Midi2SpcOptimizerConfig *effectiveOptimizerConfig =
            optimizerConfig ?: [Midi2SpcOptimizerConfig defaultConfig];
        midi2spc::OptimizerConfig optimizerConfigCpp;
        optimizerConfigCpp.removeEmptyTracks =
            effectiveOptimizerConfig.removeEmptyTracks;
        optimizerConfigCpp.enableSampleMerging =
            effectiveOptimizerConfig.enableSampleMerging;
        optimizerConfigCpp.chordTickTolerance =
            static_cast<int>(effectiveOptimizerConfig.chordTickTolerance);
        optimizerConfigCpp.minChordOccurrences =
            static_cast<int>(effectiveOptimizerConfig.minChordOccurrences);
        optimizerConfigCpp.allowPitchShiftedChordReuse =
            effectiveOptimizerConfig.allowPitchShiftedChordReuse;
        optimizerConfigCpp.defaultMergedSampleBytes =
            static_cast<std::uint32_t>(
                effectiveOptimizerConfig.defaultMergedSampleBytes
            );
        switch (effectiveOptimizerConfig.voicePriorityMode) {
            case 1:
                optimizerConfigCpp.voicePriorityMode =
                    midi2spc::VoicePriorityMode::BassLowest;
                break;
            case 2:
                optimizerConfigCpp.voicePriorityMode =
                    midi2spc::VoicePriorityMode::PerTrackWeight;
                break;
            default:
                optimizerConfigCpp.voicePriorityMode =
                    midi2spc::VoicePriorityMode::MelodyHighest;
                break;
        }
        optimizerConfigCpp.enableSmartVoiceStealing =
            effectiveOptimizerConfig.enableSmartVoiceStealing;
        optimizerConfigCpp.dropInnerChordTonesFirst =
            effectiveOptimizerConfig.dropInnerChordTonesFirst;
        optimizerConfigCpp.useAllAvailableVoices =
            effectiveOptimizerConfig.useAllAvailableVoices;
        optimizerConfigCpp.playAllSoundFontLayers =
            effectiveOptimizerConfig.playAllSoundFontLayers;
        optimizerConfigCpp.enableDynamicVoiceAllocation =
            effectiveOptimizerConfig
                .enableDynamicVoiceAllocation;
        optimizerConfigCpp.sustainTailTruncationThreshold =
            static_cast<int>(
                effectiveOptimizerConfig.sustainTailTruncationThreshold
            );
        optimizerConfigCpp.extractHardwareEcho =
            effectiveOptimizerConfig.extractHardwareEcho;
        optimizerConfigCpp.maxEchoDelay =
            static_cast<int>(effectiveOptimizerConfig.maxEchoDelay);
        optimizerConfigCpp.enableHocketChannelPacking =
            effectiveOptimizerConfig.enableHocketChannelPacking;
        optimizerConfigCpp.minHocketGapMs =
            static_cast<int>(effectiveOptimizerConfig.minHocketGapMs);
        optimizerConfigCpp.smartSampleTrim =
            effectiveOptimizerConfig.smartSampleTrim;
        optimizerConfigCpp.smartSampleTrimLevel =
            static_cast<midi2spc::SmartTrimLevel>(std::clamp<NSInteger>(
                effectiveOptimizerConfig.smartSampleTrimLevel, 0, 2));
        optimizerConfigCpp.useUniversalPlaceholderBrr =
            effectiveOptimizerConfig.useUniversalPlaceholderBrr;
        optimizerConfigCpp.enableSampleCountReduction =
            effectiveOptimizerConfig.enableSampleCountReduction;
        optimizerConfigCpp.maxAllowedSamples =
            static_cast<int>(
                effectiveOptimizerConfig.maxAllowedSamples
            );
        optimizerConfigCpp.shareSamplesAcrossSimilarGmPrograms =
            effectiveOptimizerConfig
                .shareSamplesAcrossSimilarGmPrograms;
        optimizerConfigCpp.disableChordBakingWhenSampleLimited =
            effectiveOptimizerConfig
                .disableChordBakingWhenSampleLimited;
        optimizerConfigCpp.enableParallelConversion =
            effectiveOptimizerConfig.enableParallelConversion;
        optimizerConfigCpp.maxWorkerThreads =
            static_cast<int>(
                effectiveOptimizerConfig.maxWorkerThreads
            );
        optimizerConfigCpp.enableSequenceCompression =
            effectiveOptimizerConfig.enableSequenceCompression;
        optimizerConfigCpp.targetPpq =
            static_cast<int>(
                effectiveOptimizerConfig.targetPpq
            );
        optimizerConfigCpp.extractSubroutines =
            effectiveOptimizerConfig.extractSubroutines;
        optimizerConfigCpp.enableTransposedSubroutines =
            effectiveOptimizerConfig
                .enableTransposedSubroutines;
        optimizerConfigCpp.thinContinuousControllers =
            effectiveOptimizerConfig.thinContinuousControllers;
        optimizerConfigCpp.autoAssignBundledSamples =
            effectiveOptimizerConfig
                .autoAssignBundledSamples;
        optimizerConfigCpp.proceduralFallback =
            effectiveOptimizerConfig.proceduralFallback;
        optimizerConfigCpp.enableDynamicSampleOctaves =
            effectiveOptimizerConfig
                .enableDynamicSampleOctaves;
        for (NSString *trackString in
             effectiveOptimizerConfig
                 .trackOctaveOffsets) {
            optimizerConfigCpp.trackOctaveOffsets[
                static_cast<int>(
                    trackString.integerValue
                )
            ] = static_cast<int>(
                effectiveOptimizerConfig
                    .trackOctaveOffsets[
                        trackString
                    ].integerValue
            );
        }
        for (NSString *noteString in
             effectiveOptimizerConfig
                 .drumOctaveOffsets) {
            optimizerConfigCpp.drumOctaveOffsets[
                static_cast<int>(
                    noteString.integerValue
                )
            ] = static_cast<int>(
                std::clamp<NSInteger>(
                    effectiveOptimizerConfig
                        .drumOctaveOffsets[
                            noteString
                        ].integerValue,
                    -4,
                    4
                )
            );
        }
        for (NSNumber *track in effectiveOptimizerConfig
                 .trackSampleRateCaps) {
            optimizerConfigCpp.trackSampleRateCaps[track.intValue] =
                effectiveOptimizerConfig
                    .trackSampleRateCaps[track].intValue;
        }
        for (NSNumber *note in effectiveOptimizerConfig
                 .drumSampleRateCaps) {
            optimizerConfigCpp.drumSampleRateCaps[note.intValue] =
                effectiveOptimizerConfig
                    .drumSampleRateCaps[note].intValue;
        }
        optimizerConfigCpp.soundFontPath =
            effectiveOptimizerConfig.soundFontPath
                .length > 0
            ? effectiveOptimizerConfig.soundFontPath.UTF8String
            : std::string{};
        optimizerConfigCpp.useSoundFontForSpc =
            effectiveOptimizerConfig.useSoundFontForSpc;
        optimizerConfigCpp.soundFontCacheDirectory =
            effectiveOptimizerConfig.soundFontCacheDirectory.length > 0
            ? effectiveOptimizerConfig.soundFontCacheDirectory.UTF8String
            : std::string{};
        optimizerConfigCpp.soundFontMelodicSampleRate =
            static_cast<int>(
                std::clamp<NSInteger>(
                    effectiveOptimizerConfig
                        .soundFontMelodicSampleRate,
                    4'000,
                    48'000
                )
            );
        optimizerConfigCpp
            .soundFontPercussionSampleRate =
            static_cast<int>(
                std::clamp<NSInteger>(
                    effectiveOptimizerConfig
                        .soundFontPercussionSampleRate,
                    4'000,
                    48'000
                )
            );
        optimizerConfigCpp.splitIntoParts =
            effectiveOptimizerConfig.splitIntoParts;
        optimizerConfigCpp.splitPartCount =
            static_cast<int>(
                std::clamp<NSInteger>(
                    effectiveOptimizerConfig.splitPartCount,
                    1,
                    99
                )
            );
        switch (effectiveOptimizerConfig.splitMode) {
            case 3:
                optimizerConfigCpp.splitMode =
                    midi2spc::SplitMode::AutoCapacity;
                break;
            case 1:
                optimizerConfigCpp.splitMode =
                    midi2spc::SplitMode::TimeSeconds;
                break;
            case 2:
                optimizerConfigCpp.splitMode =
                    midi2spc::SplitMode::Bars;
                break;
            default:
                optimizerConfigCpp.splitMode =
                    midi2spc::SplitMode::EqualParts;
                break;
        }
        for (NSNumber *seconds in
             effectiveOptimizerConfig
                 .splitPartLengthsSeconds) {
            optimizerConfigCpp.splitPartLengthsSeconds
                .push_back(seconds.doubleValue);
        }
        for (NSNumber *bars in
             effectiveOptimizerConfig
                 .splitPartLengthsBars) {
            optimizerConfigCpp.splitPartLengthsBars
                .push_back(
                    static_cast<int>(
                        std::max<NSInteger>(
                            0,
                            bars.integerValue
                        )
                    )
                );
        }
        for (NSString *sourceString in
             effectiveOptimizerConfig.mergedTrackTargets) {
            NSNumber *target =
                effectiveOptimizerConfig
                    .mergedTrackTargets[sourceString];
            optimizerConfigCpp.mergedTrackTargets[
                static_cast<int>(sourceString.integerValue)
            ] = static_cast<int>(target.integerValue);
        }
        for (NSString *noteString in
             effectiveOptimizerConfig
                 .drumSampleAssignments) {
            NSString *samplePath =
                effectiveOptimizerConfig
                    .drumSampleAssignments[noteString];
            optimizerConfigCpp.drumSampleAssignments[
                static_cast<int>(noteString.integerValue)
            ] = samplePath.UTF8String;
        }
        optimizerConfigCpp.enableDrumBaking =
            effectiveOptimizerConfig.enableDrumBaking;
        optimizerConfigCpp.drumBakeBudgetBytes =
            static_cast<std::uint32_t>(
                effectiveOptimizerConfig.drumBakeBudgetBytes
            );
        optimizerConfigCpp.drumBakeMinHits =
            static_cast<int>(effectiveOptimizerConfig.drumBakeMinHits);
        optimizerConfigCpp.drumBakeWindowTicks =
            static_cast<int>(effectiveOptimizerConfig.drumBakeWindowTicks);
        optimizerConfigCpp.drumBakeDbStep =
            effectiveOptimizerConfig.drumBakeDbStep;
        optimizerConfigCpp.drumBakeSampleRate =
            static_cast<int>(effectiveOptimizerConfig.drumBakeSampleRate);
        optimizerConfigCpp.detectEchoChannels =
            effectiveOptimizerConfig.detectEchoChannels;
        optimizerConfigCpp.trackerSampleDownsampling =
            static_cast<midi2spc::TrackerSampleDownsampling>(
                std::clamp<NSInteger>(
                    effectiveOptimizerConfig.trackerSampleDownsampling,
                    0,
                    4
                )
            );
        for (NSString *trackString in
             effectiveOptimizerConfig
                 .disabledTrackEffects) {
            std::set<int>& effects =
                optimizerConfigCpp
                    .disabledTrackEffects[
                        static_cast<int>(
                            trackString.integerValue
                        )
                    ];
            for (NSNumber *effect in
                 effectiveOptimizerConfig
                     .disabledTrackEffects[
                         trackString
                     ]) {
                effects.insert(
                    static_cast<int>(
                        effect.integerValue
                    )
                );
            }
        }
        optimizerConfigCpp.isolatedPartStartTick =
            static_cast<std::int64_t>(
                effectiveOptimizerConfig
                    .isolatedPartStartTick
            );
        optimizerConfigCpp.isolatedPartEndTick =
            static_cast<std::int64_t>(
                effectiveOptimizerConfig
                    .isolatedPartEndTick
            );
        if (effectiveOptimizerConfig.barebonesProbe) {
            midi2spc::disableOptionalOptimizations(
                optimizerConfigCpp
            );
            optimizerConfigCpp.detectEchoChannels = false;
        }
        for (NSNumber *note in
             effectiveOptimizerConfig.mutedDrumNotes) {
            optimizerConfigCpp.mutedDrumNotes.insert(
                static_cast<std::uint8_t>(
                    std::clamp<NSInteger>(
                        note.integerValue,
                        0,
                        127
                    )
                )
            );
        }
        midi2spc::SongIR parsedSong =
            midi2spc::loadSongAsSongIR(
                filePath,
                optimizerConfigCpp
            );
        optimizerConfigCpp.drumTrackOverrides.assign(
            parsedSong.tracks.size(),
            0
        );
        for (NSNumber *trackIndex in
             effectiveOptimizerConfig.forcedDrumTrackIndices) {
            const std::size_t index =
                static_cast<std::size_t>(
                    std::max<NSInteger>(
                        0,
                        trackIndex.integerValue
                    )
                );
            if (index <
                optimizerConfigCpp.drumTrackOverrides.size()) {
                optimizerConfigCpp.drumTrackOverrides[index] = 1;
            }
        }
        for (NSNumber *trackIndex in
             effectiveOptimizerConfig.forcedMelodicTrackIndices) {
            const std::size_t index =
                static_cast<std::size_t>(
                    std::max<NSInteger>(
                        0,
                        trackIndex.integerValue
                    )
                );
            if (index <
                optimizerConfigCpp.drumTrackOverrides.size()) {
                optimizerConfigCpp.drumTrackOverrides[index] = -1;
            }
        }
        for (NSString *trackIndexString in
             effectiveOptimizerConfig.trackSampleAssignments) {
            NSString *samplePath =
                effectiveOptimizerConfig.trackSampleAssignments[
                    trackIndexString
                ];
            const int trackIndex =
                trackIndexString.integerValue;
            if (trackIndex >= 0 &&
                static_cast<std::size_t>(trackIndex) <
                    parsedSong.tracks.size() &&
                samplePath.length > 0) {
                optimizerConfigCpp.trackSampleAssignments[
                    trackIndex
                ] = samplePath.UTF8String;
            }
        }

        optimizerConfigCpp.disableMelodicNotes = effectiveOptimizerConfig.disableMelodicNotes;
        optimizerConfigCpp.disablePercussionNotes = effectiveOptimizerConfig.disablePercussionNotes;
        if (effectiveOptimizerConfig.disabledTrackIndices.count > 0) {
            optimizerConfigCpp.enabledTracks.assign(
                parsedSong.tracks.size(),
                true
            );
            for (NSNumber *index in
                 effectiveOptimizerConfig.disabledTrackIndices) {
                const std::size_t trackIndex =
                    static_cast<std::size_t>(
                        std::max<NSInteger>(0, index.integerValue)
                    );
                if (trackIndex <
                    optimizerConfigCpp.enabledTracks.size()) {
                    optimizerConfigCpp.enabledTracks[trackIndex] =
                        false;
                }
            }
        }

        if (optimizerConfigCpp.enableDrumBaking &&
            !optimizerConfigCpp.useSoundFontForSpc) {
            midi2spc::assignBundledDrumSamplesForBaking(
                optimizerConfigCpp,
                parsedSong,
                *bundledSampleBank()
            );
        }
        // An analysis sizes the samples without encoding them. A conversion
        // encodes the song's samples whole, storing each one it misses.
        optimizerConfigCpp.deferSampleEncoding = !converting;
        if (converting) {
            optimizerConfigCpp.soundFontCacheDirectory = run->cacheRoot;
            optimizerConfigCpp.useSoundFontCache = true;
            optimizerConfigCpp.soundFontCacheWriteOnMiss = true;
            optimizerConfigCpp.splitIntoParts = false;
            optimizerConfigCpp.soundFontConversionHooks = &run->hooks;
        }

        // Tracker songs take the fitting conversion, which lowers the sample
        // rate when the image overflows ARAM, the same as the CLI.
        midi2spc::CompilationResult compilation =
            parsedSong.source_format == midi2spc::ir::SourceFormat::Midi
                ? midi2spc::Compiler(bundledSampleBank()).compile(
                      parsedSong,
                      optimizerConfigCpp
                  )
                : midi2spc::compileTrackerFile(
                      parsedSong.source_path,
                      optimizerConfigCpp
                  ).compilation;
        const midi2spc::EchoOptimizationResult& echoResult =
            compilation.echo;
        const midi2spc::ChannelPackingResult& packingResult =
            compilation.channelPacking;
        const midi2spc::VoiceAllocationResult& allocationResult =
            compilation.voiceAllocation;
        const midi2spc::SongIR& song =
            compilation.optimizedSong;
        const midi2spc::PolyphonyStats& originalPolyphony =
            compilation.originalPolyphony;
        const midi2spc::PolyphonyStats& polyphony =
            compilation.compactedPolyphony;
        const midi2spc::SpcCompilationResult& compiledSpc =
            compilation.spc;
        if (converting) {
            run->spc = compilation.spc;
        }

        Midi2SpcAnalysis *analysis = [[Midi2SpcAnalysis alloc] init];
        analysis.spcDataDeferred = !converting;
        analysis.sourcePath =
            [[NSString alloc] initWithUTF8String:song.source_path.c_str()];
        analysis.ticksPerQuarterNote = song.ticks_per_quarter_note;
        analysis.durationTicks =
            static_cast<NSInteger>(song.duration_ticks);
        analysis.trackCount =
            static_cast<NSInteger>(song.tracks.size());
        analysis.tempoEventCount =
            static_cast<NSInteger>(song.tempo_events.size());
        analysis.timeSignatureCount =
            static_cast<NSInteger>(song.time_signatures.size());
        analysis.sustainSpanCount =
            static_cast<NSInteger>(song.sustain_spans.size());
        analysis.maxSimultaneousNotes =
            polyphony.max_simultaneous_notes;
        analysis.averageVoiceDensity =
            polyphony.average_voice_density;
        analysis.originalPeakPolyphony =
            originalPolyphony.max_simultaneous_notes;
        analysis.compactedPeakPolyphony =
            polyphony.max_simultaneous_notes;
        analysis.totalVoiceSteals =
            allocationResult.totalVoiceSteals;
        analysis.droppedVoiceNotes =
            static_cast<NSInteger>(
                allocationResult.droppedNoteCount
            );
        analysis.truncatedVoiceNotes =
            static_cast<NSInteger>(
                allocationResult.truncatedNoteCount
            );
        analysis.emittedNoteOnCount =
            static_cast<NSInteger>(
                compiledSpc.emittedNoteOnCount
            );
        analysis.echoDelay = echoResult.parameters.edl;
        analysis.echoFeedback = echoResult.parameters.efb;
        analysis.echoVolumeLeft = echoResult.parameters.evolLeft;
        analysis.echoVolumeRight = echoResult.parameters.evolRight;
        analysis.echoAramBytes =
            static_cast<NSInteger>(echoResult.echoAramBytes);
        analysis.echoNotesRemoved =
            static_cast<NSInteger>(echoResult.removedNoteCount);
        analysis.channelsFreed = packingResult.channelsFreed;
        analysis.requiredSampleCount =
            static_cast<NSInteger>(compiledSpc.sampleCount);
        analysis.rawSequenceBytes =
            static_cast<NSInteger>(
                compiledSpc.rawSequenceBytes
            );
        analysis.compressedSequenceBytes =
            static_cast<NSInteger>(
                compiledSpc.sequenceBytes
            );
        analysis.sequenceSubroutines =
            static_cast<NSInteger>(
                compiledSpc.sequenceSubroutines
            );
        analysis.sequenceLoops =
            static_cast<NSInteger>(
                compiledSpc.sequenceLoops
            );
        analysis.exceedsAramBudget =
            compilation.exceedsAramBudget;
        analysis.exceedsMaxSampleCount =
            compilation.exceedsMaxSampleCount;
        analysis.canExportSpc =
            compilation.canExportSpc;
        {
            NSMutableArray<NSNumber *> *rates = [NSMutableArray array];
            for (const midi2spc::EmbeddedSample& sample :
                 song.embedded_samples) {
                [rates addObject:@(sample.sampleRate)];
            }
            analysis.storedSampleRates = rates;
        }
        analysis.tempoBPM =
            song.tempo_events.empty()
                ? 0.0
                : song.tempo_events.front().bpm;
        analysis.durationSeconds =
            sourceTickSeconds(song, song.duration_ticks);
        NSMutableArray<Midi2SpcTempoPoint *> *tempoMap =
            [[NSMutableArray alloc] init];
        for (const midi2spc::TempoEvent& tempo : song.tempo_events) {
            Midi2SpcTempoPoint *point = [[Midi2SpcTempoPoint alloc] init];
            point.tick = static_cast<NSInteger>(tempo.tick);
            point.bpm = tempo.bpm;
            [tempoMap addObject:point];
        }
        analysis.tempoMap = tempoMap;
        NSMutableArray<Midi2SpcTimeSignaturePoint *> *timeSignatureMap =
            [[NSMutableArray alloc] init];
        for (const midi2spc::TimeSignatureEvent& signature :
             song.time_signatures) {
            Midi2SpcTimeSignaturePoint *point =
                [[Midi2SpcTimeSignaturePoint alloc] init];
            point.tick = static_cast<NSInteger>(signature.tick);
            point.numerator = signature.numerator;
            point.denominator = signature.denominator;
            [timeSignatureMap addObject:point];
        }
        analysis.timeSignatureMap = timeSignatureMap;
        if (!compiledSpc.data.empty()) {
            analysis.compiledSpcData =
                [NSData dataWithBytes:compiledSpc.data.data()
                               length:compiledSpc.data.size()];
        }

        std::map<int, const midi2spc::SoundFontRowInfo *>
            trackSoundFontRows;
        std::map<int, const midi2spc::SoundFontRowInfo *>
            drumSoundFontRows;
        for (const midi2spc::SoundFontRowInfo& row :
             compiledSpc.soundFontRows) {
            if (row.plan.drum) {
                drumSoundFontRows[row.plan.midiNote] = &row;
            } else {
                trackSoundFontRows[row.plan.trackIndex] = &row;
            }
        }
        NSMutableArray<Midi2SpcTrackSummary *> *tracks =
            [[NSMutableArray alloc] init];
        NSInteger noteCount = 0;
        for (const midi2spc::Track &track :
             compilation.sourceSong.tracks) {
            Midi2SpcTrackSummary *summary =
                [[Midi2SpcTrackSummary alloc] init];
            summary.trackIndex = track.index;
            summary.name =
                [[NSString alloc] initWithUTF8String:track.name.c_str()];
            summary.noteCount =
                static_cast<NSInteger>(track.notes.size());
            summary.representativeMidiNote =
                track.notes.empty()
                    ? 60
                    : track.notes[
                        track.notes.size() / 2
                    ].pitch;
            NSMutableArray<NSString *> *channelNames =
                [[NSMutableArray alloc] init];
            for (const int channel : track.channels) {
                [channelNames addObject:
                    [NSString stringWithFormat:@"%d", channel + 1]];
            }
            summary.midiChannels =
                channelNames.count > 0
                    ? [channelNames
                        componentsJoinedByString:@", "]
                    : @"—";
            summary.gmInstrumentName =
                [[NSString alloc]
                    initWithUTF8String:
                        track.gm_instrument_name.c_str()];
            const bool manuallyEnabled =
                optimizerConfigCpp.enabledTracks.empty() ||
                (static_cast<std::size_t>(std::max(
                    0,
                    track.index
                )) < optimizerConfigCpp.enabledTracks.size() &&
                 optimizerConfigCpp.enabledTracks[
                    static_cast<std::size_t>(track.index)
                 ]);
            summary.enabled =
                manuallyEnabled &&
                !(effectiveOptimizerConfig.removeEmptyTracks &&
                  track.notes.empty());
            summary.isDrumTrack = track.isDrumTrack;
            summary.drumDetectionReason =
                [[NSString alloc]
                    initWithUTF8String:
                        track.drumDetectionReason.c_str()];
            const auto assignment =
                optimizerConfigCpp.trackSampleAssignments.find(
                    track.index
                );
            summary.assignedSamplePath =
                assignment !=
                    optimizerConfigCpp.trackSampleAssignments.end()
                    ? [[NSString alloc]
                        initWithUTF8String:
                            assignment->second.c_str()]
                    : @"";
            if (summary.assignedSamplePath.length == 0 &&
                effectiveOptimizerConfig
                    .autoAssignBundledSamples) {
                const auto automatic =
                    std::find_if(
                        allocationResult
                            .allocations.begin(),
                        allocationResult
                            .allocations.end(),
                        [&](const midi2spc::
                                AllocatedVoice& voice) {
                            return voice.trackIndex ==
                                       track.index &&
                                   !voice
                                        .bundledSamplePath
                                        .empty();
                        }
                    );
                if (automatic !=
                    allocationResult.allocations.end()) {
                    summary.assignedSamplePath =
                        [[NSString alloc]
                            initWithUTF8String:
                                automatic
                                    ->bundledSamplePath
                                    .c_str()];
                }
            }
            summary.hasPitchBend = track.hasPitchBend;
            summary.hasSustain = track.hasSustain;
            summary.controllerEventCount =
                static_cast<NSInteger>(
                    track.controllerEventCount
                );
            summary.canAssignTrackSample =
                !track.isDrumTrack;
            const auto noiseNotes =
                compiledSpc.hardwareNoiseNotesByTrack.find(
                    track.index
                );
            summary.hardwareNoiseNoteCount =
                noiseNotes !=
                        compiledSpc.hardwareNoiseNotesByTrack.end()
                    ? static_cast<NSInteger>(noiseNotes->second)
                    : 0;
            const auto soundFontRow =
                trackSoundFontRows.find(track.index);
            applySoundFontRow(
                summary,
                soundFontRow != trackSoundFontRows.end()
                    ? soundFontRow->second
                    : nullptr
            );
            const auto mergeTarget =
                optimizerConfigCpp
                    .mergedTrackTargets.find(
                        track.index
                    );
            summary.mergedIntoTrackIndex =
                mergeTarget !=
                    optimizerConfigCpp
                        .mergedTrackTargets.end()
                ? mergeTarget->second
                : -1;
            NSMutableArray<Midi2SpcTrackEffect *> *
                trackEffects =
                    [[NSMutableArray alloc] init];
            for (const midi2spc::TrackEffect&
                 sourceEffect : track.effects) {
                Midi2SpcTrackEffect *effect =
                    [[Midi2SpcTrackEffect alloc]
                        init];
                effect.effectId =
                    sourceEffect.effectId;
                effect.name =
                    [[NSString alloc]
                        initWithUTF8String:
                            sourceEffect
                                .name.c_str()];
                effect.eventCount =
                    static_cast<NSInteger>(
                        sourceEffect.eventCount
                    );
                [trackEffects addObject:effect];
            }
            summary.effects = trackEffects;
            if (summary.mergedIntoTrackIndex >= 0) {
                summary.enabled = NO;
            }
            [tracks addObject:summary];
            noteCount += summary.enabled
                ? static_cast<NSInteger>(track.notes.size())
                : 0;
        }
        analysis.tracks = tracks;
        analysis.noteCount = noteCount;

        NSMutableArray<Midi2SpcChannelEvent *> *channelEvents =
            [[NSMutableArray alloc] init];
        for (const midi2spc::AllocatedVoice& voice :
             allocationResult.allocations) {
            Midi2SpcChannelEvent *event =
                [[Midi2SpcChannelEvent alloc] init];
            event.channel = voice.channel;
            event.trackIndex = voice.trackIndex;
            event.startTick =
                static_cast<NSInteger>(voice.startTick);
            event.durationTicks =
                static_cast<NSInteger>(voice.durationTicks);
            event.pitch = voice.pitch;
            event.srcn = voice.srcn;
            event.bakedSampleId = voice.bakedSampleId;
            event.voiceSteal = NO;
            [channelEvents addObject:event];
        }
        for (const midi2spc::VoiceStealEvent& steal :
             allocationResult.stealEvents) {
            Midi2SpcChannelEvent *event =
                [[Midi2SpcChannelEvent alloc] init];
            event.channel = steal.channel;
            event.trackIndex = steal.incomingTrackIndex;
            event.startTick =
                static_cast<NSInteger>(steal.tick);
            event.durationTicks = 0;
            event.pitch = steal.incomingPitch;
            event.srcn = -1;
            event.bakedSampleId = -1;
            event.voiceSteal = YES;
            [channelEvents addObject:event];
        }
        analysis.channelEvents = channelEvents;

        NSMutableArray<Midi2SpcDrumPieceUsage *> *drumKit =
            [[NSMutableArray alloc] init];
        for (const midi2spc::DrumKitPieceUsage& piece :
             compilation.drumKit) {
            Midi2SpcDrumPieceUsage *usage =
                [[Midi2SpcDrumPieceUsage alloc] init];
            usage.noteNumber = piece.noteNumber;
            usage.name =
                [[NSString alloc]
                    initWithUTF8String:piece.name.c_str()];
            usage.category =
                drumCategoryName(piece.category);
            usage.hitCount =
                static_cast<NSInteger>(piece.hitCount);
            usage.projectedBrrBytes = 0;
            const auto manual =
                optimizerConfigCpp
                    .drumSampleAssignments.find(
                        piece.noteNumber
                    );
            if (manual !=
                optimizerConfigCpp
                    .drumSampleAssignments.end()) {
                usage.assignedSamplePath =
                    [[NSString alloc]
                        initWithUTF8String:
                            manual->second
                                .c_str()];
            } else if (
                effectiveOptimizerConfig
                    .autoAssignBundledSamples
            ) {
                const auto automatic =
                    bundledSampleBank()
                        ->bestDrumSample(
                            piece.noteNumber,
                            piece.name
                        );
                usage.assignedSamplePath =
                    automatic.has_value()
                        ? [[NSString alloc]
                            initWithUTF8String:
                                automatic
                                    ->c_str()]
                        : @"";
            } else {
                usage.assignedSamplePath =
                    @"";
            }
            const auto soundFontRow =
                drumSoundFontRows.find(piece.noteNumber);
            applySoundFontRow(
                usage,
                soundFontRow != drumSoundFontRows.end()
                    ? soundFontRow->second
                    : nullptr
            );
            // The BRR bytes the piece really takes: the SoundFont row's
            // samples, or the assigned bundled sample.
            if (effectiveOptimizerConfig.useUniversalPlaceholderBrr) {
                usage.projectedBrrBytes = 18;
            } else if (soundFontRow != drumSoundFontRows.end()) {
                usage.projectedBrrBytes = soundFontRow->second->sampleBytes;
            } else if (usage.assignedSamplePath.length > 0) {
                const std::optional<midi2spc::BrrSample> bundled =
                    bundledSampleBank()->addmusicKSample(
                        usage.assignedSamplePath.UTF8String
                    );
                usage.projectedBrrBytes =
                    bundled.has_value()
                        ? static_cast<NSInteger>(bundled->bytes.size())
                        : 0;
            }
            [drumKit addObject:usage];
        }
        analysis.drumKit = drumKit;

        NSMutableArray<Midi2SpcBakedDrumCombo *> *bakedDrumCombos =
            [[NSMutableArray alloc] init];
        for (const midi2spc::BakedDrumCombo& combo :
             compilation.drumBaking.combos) {
            NSMutableArray<NSString *> *notes =
                [[NSMutableArray alloc] init];
            for (const int pitch : combo.pitches) {
                [notes addObject:
                    [[NSString alloc] initWithUTF8String:
                        midi2spc::drumBakeNoteName(pitch).c_str()]];
            }
            NSMutableArray<NSNumber *> *gains =
                [[NSMutableArray alloc] init];
            for (const double gainDb : combo.gainsDb) {
                [gains addObject:@(gainDb)];
            }
            Midi2SpcBakedDrumCombo *bakedCombo =
                [[Midi2SpcBakedDrumCombo alloc] init];
            bakedCombo.notes = notes;
            bakedCombo.gainsDb = gains;
            bakedCombo.hitCount =
                static_cast<NSInteger>(combo.hitCount);
            bakedCombo.voicesSaved =
                static_cast<NSInteger>(combo.voicesSaved);
            bakedCombo.brrBytes =
                static_cast<NSInteger>(combo.brrBytes);
            [bakedDrumCombos addObject:bakedCombo];
        }
        analysis.bakedDrumCombos = bakedDrumCombos;
        analysis.bakedDrumBytes =
            static_cast<NSInteger>(compilation.drumBaking.bakedBytes);
        analysis.drumTriggersSaved =
            static_cast<NSInteger>(compilation.drumBaking.triggersSaved);

        NSMutableArray<Midi2SpcBundledSample *> *
            bundledSamples =
                [[NSMutableArray alloc] init];
        for (const midi2spc::AddmusicKSampleInfo& info :
             bundledSampleBank()->addmusicKCatalog()) {
            Midi2SpcBundledSample *sample =
                [[Midi2SpcBundledSample alloc] init];
            sample.relativePath =
                [[NSString alloc]
                    initWithUTF8String:
                        info.relativePath.c_str()];
            sample.displayName =
                [[NSString alloc]
                    initWithUTF8String:
                        info.displayName.c_str()];
            NSMutableArray<NSString *> *categories =
                [[NSMutableArray alloc] init];
            for (const std::string& category :
                 info.categories) {
                [categories addObject:
                    [[NSString alloc]
                        initWithUTF8String:
                            category.c_str()]];
            }
            sample.categories = categories;
            sample.byteCount =
                static_cast<NSInteger>(info.byteCount);
            sample.rootPitch = info.rootPitch;
            [bundledSamples addObject:sample];
        }
        analysis.bundledSamples = bundledSamples;

        NSMutableArray<Midi2SpcSplitPart *> *
            splitParts =
                [[NSMutableArray alloc] init];
        for (const auto& sourcePart :
             compilation.splitParts) {
            Midi2SpcSplitPart *part =
                [[Midi2SpcSplitPart alloc] init];
            part.partIndex = sourcePart.index;
            part.startTick =
                static_cast<NSInteger>(
                    sourcePart.startTick
                );
            part.endTick =
                static_cast<NSInteger>(
                    sourcePart.endTick
                );
            part.startSeconds =
                sourcePart.startSeconds;
            part.endSeconds =
                sourcePart.endSeconds;
            part.startBar = sourcePart.startBar;
            part.endBar = sourcePart.endBar;
            part.aramBytes =
                static_cast<NSInteger>(
                    sourcePart.aramBudget.used()
                );
            part.sampleCount =
                static_cast<NSInteger>(
                    sourcePart.sampleCount
                );
            part.canExportSpc =
                sourcePart.canExportSpc;
            if (!sourcePart.spc.data.empty()) {
                part.compiledSpcData =
                    [NSData dataWithBytes:
                        sourcePart.spc.data.data()
                                    length:
                        sourcePart.spc.data.size()];
            }
            NSMutableArray<NSString *> *
                partBlockers =
                    [[NSMutableArray alloc] init];
            for (const std::string& blocker :
                 sourcePart.spc.blockers) {
                [partBlockers addObject:
                    [[NSString alloc]
                        initWithUTF8String:
                            blocker.c_str()]];
            }
            part.blockerReasons = partBlockers;
            [splitParts addObject:part];
        }
        analysis.splitParts = splitParts;
        analysis.soundFontPath =
            effectiveOptimizerConfig.soundFontPath
                ?: @"";
        analysis.soundFontName =
            analysis.soundFontPath.length > 0
            ? analysis.soundFontPath
                  .lastPathComponent
            : @"No SoundFont";
        if (analysis.soundFontPath.length > 0) {
            const midi2spc::SoundFontBank
                soundFont(
                    std::filesystem::path(
                        analysis
                            .soundFontPath
                            .UTF8String
                    )
                );
            analysis.soundFontPresetCount =
                static_cast<NSInteger>(
                    soundFont.presets().size()
                );
        } else {
            analysis.soundFontPresetCount = 0;
        }
        analysis.previewDisabledTrackIndices =
            effectiveOptimizerConfig
                .disabledTrackIndices;
        analysis.previewMutedDrumNotes =
            effectiveOptimizerConfig
                .mutedDrumNotes;
        analysis.previewDisableMelodicNotes = effectiveOptimizerConfig.disableMelodicNotes;
        analysis.previewDisablePercussionNotes = effectiveOptimizerConfig.disablePercussionNotes;
        analysis.previewForcedDrumTrackIndices =
            effectiveOptimizerConfig
                .forcedDrumTrackIndices;
        analysis.previewForcedMelodicTrackIndices =
            effectiveOptimizerConfig
                .forcedMelodicTrackIndices;
        analysis.previewDisabledTrackEffects =
            effectiveOptimizerConfig
                .disabledTrackEffects;

        midi2spc::AramBudget budget =
            compiledSpc.aramBudget;
        Midi2SpcAramUsage *aramUsage =
            [[Midi2SpcAramUsage alloc] init];
        aramUsage.capacity =
            static_cast<NSInteger>(midi2spc::AramBudget::capacity);
        aramUsage.used =
            static_cast<NSInteger>(budget.used());
        aramUsage.remaining =
            static_cast<NSInteger>(budget.remaining());
        aramUsage.overflow =
            static_cast<NSInteger>(budget.overflow());
        aramUsage.driverBytes =
            static_cast<NSInteger>(budget.driver_code);
        aramUsage.echoBytes =
            static_cast<NSInteger>(budget.echo_buffer);
        aramUsage.directoryBytes =
            static_cast<NSInteger>(budget.sample_directory);
        aramUsage.sequenceBytes =
            static_cast<NSInteger>(budget.sequence_bytecode);
        aramUsage.brrPoolBytes =
            static_cast<NSInteger>(budget.brr_sample_pool);
        analysis.aramUsage = aramUsage;
        NSMutableArray<NSString *> *warnings =
            [[NSMutableArray alloc] init];
        for (const std::string& warning :
             compilation.validationWarnings) {
            [warnings addObject:
                [[NSString alloc]
                    initWithUTF8String:warning.c_str()]];
        }
        analysis.validationWarnings = warnings;
        NSMutableArray<NSString *> *blockers =
            [[NSMutableArray alloc] init];
        for (const std::string& blocker :
             compilation.blockerReasons) {
            [blockers addObject:
                [[NSString alloc]
                    initWithUTF8String:blocker.c_str()]];
        }
        analysis.blockerReasons = blockers;

        NSMutableArray<NSString *> *diagnostics =
            [[NSMutableArray alloc] init];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Loaded %@", path.lastPathComponent]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Ticks per quarter note: %ld",
             (long)song.ticks_per_quarter_note]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Duration: %ld ticks",
             (long)song.duration_ticks]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Tracks: %ld",
             (long)song.tracks.size()]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Notes: %ld",
             (long)noteCount]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Tempo events: %ld",
             (long)song.tempo_events.size()]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Sustain spans: %ld",
             (long)song.sustain_spans.size()]];
        NSInteger detectedDrumTracks = 0;
        for (const midi2spc::Track& track :
             compilation.sourceSong.tracks) {
            if (track.isDrumTrack) {
                ++detectedDrumTracks;
            }
        }
        [diagnostics addObject:
            [NSString stringWithFormat:
                @"Detected drum tracks: %ld, percussion pieces: %ld",
             (long)detectedDrumTracks,
             (long)compilation.drumKit.size()]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Merged sample recipes: %ld",
             (long)compilation.mergedSamples.size()]];
        [diagnostics addObject:
            [NSString stringWithFormat:
                @"Merged recipe estimate: %ld bytes; actual sample pool: %ld bytes",
             (long)echoResult.aramBudget.brr_sample_pool,
             (long)budget.brr_sample_pool]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Echo notes removed: %ld",
             (long)echoResult.removedNoteCount]];
        [diagnostics addObject:
            [NSString stringWithFormat:
                @"Echo EDL=%d EFB=%d EVOL L=%d R=%d ARAM=%ld bytes",
             echoResult.parameters.edl,
             echoResult.parameters.efb,
             echoResult.parameters.evolLeft,
             echoResult.parameters.evolRight,
             (long)echoResult.echoAramBytes]];
        [diagnostics addObject:
            [NSString stringWithFormat:
                @"Hardware echo FIR: %d %d %d %d %d %d %d %d",
             echoResult.parameters.fir[0],
             echoResult.parameters.fir[1],
             echoResult.parameters.fir[2],
             echoResult.parameters.fir[3],
             echoResult.parameters.fir[4],
             echoResult.parameters.fir[5],
             echoResult.parameters.fir[6],
             echoResult.parameters.fir[7]]];
        [diagnostics addObject:
            [NSString stringWithFormat:
                @"Hocket channels: %ld -> %ld (freed %ld)",
             (long)packingResult.originalChannelCount,
             (long)packingResult.packedChannelCount,
             (long)packingResult.channelsFreed]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Max simultaneous voices: %ld",
             (long)polyphony.max_simultaneous_notes]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Original peak polyphony: %ld",
             (long)originalPolyphony.max_simultaneous_notes]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Compacted peak polyphony: %ld",
             (long)polyphony.max_simultaneous_notes]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Total voice steals: %ld",
             (long)allocationResult.totalVoiceSteals]];
        [diagnostics addObject:
            [NSString stringWithFormat:
                @"Voice fidelity: %ld note-ons, %ld drops, %ld truncated tails; SPC emits %ld note-ons",
             (long)allocationResult.allocatedNoteCount,
             (long)allocationResult.droppedNoteCount,
             (long)allocationResult.truncatedNoteCount,
             (long)compiledSpc.emittedNoteOnCount]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Average voice density: %.4f",
             polyphony.average_voice_density]];
        [diagnostics addObject:
            [NSString stringWithFormat:@"Required samples: %ld / 256",
             (long)compiledSpc.sampleCount]];
        [diagnostics addObject:
            [NSString stringWithFormat:
                @"Sequence bytes: %ld raw -> %ld compressed (%ld subroutines, %ld loops)",
             (long)compiledSpc.rawSequenceBytes,
             (long)compiledSpc.sequenceBytes,
             (long)compiledSpc.sequenceSubroutines,
             (long)compiledSpc.sequenceLoops]];
        for (NSString *warning in warnings) {
            [diagnostics addObject:
                [NSString stringWithFormat:@"Warning: %@", warning]];
        }
        for (NSString *blocker in blockers) {
            [diagnostics addObject:
                [NSString stringWithFormat:@"Blocker: %@", blocker]];
        }
        if (compiledSpc.validSpcImage) {
            [diagnostics addObject:
                [NSString stringWithFormat:
                    @"SPC samples: %ld, driver: %ld bytes, sequence: %ld bytes",
                 (long)compiledSpc.sampleCount,
                 (long)compiledSpc.driverBytes,
                 (long)compiledSpc.sequenceBytes]];
        }
        analysis.diagnostics = diagnostics;

        if (!converting) {
            // The full-compile config, for building the SPC image on demand.
            midi2spc::OptimizerConfig fullConfig = optimizerConfigCpp;
            fullConfig.deferSampleEncoding = false;
            std::lock_guard lock(
                previewRegistryMutex
            );
            const auto key = reinterpret_cast<std::uintptr_t>(
                (__bridge void*)analysis
            );
            previewOptimizerRegistry[key] = fullConfig;
            previewSongRegistry[key] =
                std::make_shared<const midi2spc::SongIR>(
                    std::move(parsedSong)
                );
        }
        return analysis;
    } catch (const std::exception &exception) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:1
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        [NSString stringWithUTF8String:exception.what()]
                }];
        }
        return nil;
    } catch (...) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:2
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        @"An unknown MIDI parsing error occurred."
                }];
        }
        return nil;
    }
}

+ (void)completeSpcDataForAnalysis:(Midi2SpcAnalysis *)analysis {
    if (!analysis.spcDataDeferred) {
        return;
    }
    std::shared_ptr<const midi2spc::SongIR> song;
    std::optional<midi2spc::OptimizerConfig> config;
    {
        std::lock_guard lock(previewRegistryMutex);
        const auto key = reinterpret_cast<std::uintptr_t>(
            (__bridge void*)analysis
        );
        const auto songEntry = previewSongRegistry.find(key);
        const auto configEntry = previewOptimizerRegistry.find(key);
        if (songEntry == previewSongRegistry.end() ||
            configEntry == previewOptimizerRegistry.end()) {
            return;
        }
        song = songEntry->second;
        config = configEntry->second;
    }
    // Tracker songs take the fitting conversion, as in the analysis path.
    const midi2spc::CompilationResult compilation =
        song->source_format == midi2spc::ir::SourceFormat::Midi
            ? midi2spc::Compiler(bundledSampleBank()).compile(*song, *config)
            : midi2spc::compileTrackerFile(song->source_path, *config).compilation;
    if (!compilation.spc.data.empty()) {
        analysis.compiledSpcData = [NSData
            dataWithBytes:compilation.spc.data.data()
                   length:compilation.spc.data.size()];
    }
    const NSUInteger partCount = std::min<NSUInteger>(
        analysis.splitParts.count,
        compilation.splitParts.size()
    );
    for (NSUInteger index = 0; index < partCount; ++index) {
        const auto& sourcePart = compilation.splitParts[index];
        Midi2SpcSplitPart *part = analysis.splitParts[index];
        if (!sourcePart.spc.data.empty()) {
            part.compiledSpcData = [NSData
                dataWithBytes:sourcePart.spc.data.data()
                       length:sourcePart.spc.data.size()];
        }
    }
    analysis.spcDataDeferred = NO;
}

+ (BOOL)exportSPCToURL:(NSURL *)url
          fromAnalysis:(Midi2SpcAnalysis *)analysis
                 error:(NSError **)error {
    [self completeSpcDataForAnalysis:analysis];
    if (!analysis.canExportSpc ||
        analysis.compiledSpcData.length != 0x10200) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:3
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        analysis.blockerReasons.count > 0
                            ? [analysis.blockerReasons
                                componentsJoinedByString:@"; "]
                            : @"This analysis is not valid for SPC export."
                }];
        }
        return NO;
    }
    return [analysis.compiledSpcData
        writeToURL:url
          options:NSDataWritingAtomic
            error:error];
}

+ (nullable Midi2SpcLiveProgram *)prepareLivePreviewFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                                            error:
        (NSError **)error {
    [self completeSpcDataForAnalysis:analysis];
    constexpr double kRate = 32'000.0;
    try {
        auto program = std::make_shared<LiveProgram>();
        if (analysis.compiledSpcData.length != 0x10200) {
            midi2spc::OptimizerConfig config;
            {
                std::lock_guard lock(previewRegistryMutex);
                const auto found =
                    previewOptimizerRegistry.find(
                        reinterpret_cast<std::uintptr_t>(
                            (__bridge void*)analysis
                        )
                    );
                if (found == previewOptimizerRegistry.end()) {
                    throw std::runtime_error(
                        "Preview settings for this analysis are no longer available"
                    );
                }
                config = found->second;
            }
            const midi2spc::SongIR song =
                midi2spc::loadSongAsSongIR(
                    analysis.sourcePath.UTF8String,
                    config
                );
            const std::vector<midi2spc::PreviewSegment> segments =
                midi2spc::compilePreviewSegments(
                    song,
                    0,
                    song.duration_ticks,
                    config,
                    bundledSampleBank()
                );
            // Each segment is rendered from its own start, and only its keep window is output, as the offline
            // preview does. The emulator runs the lead-in (skipFrames) before the output begins.
            for (const midi2spc::PreviewSegment& segment : segments) {
                const midi2spc::PreviewKeepWindow keep =
                    midi2spc::previewKeepWindow(segment, 32'000);
                LiveSegment out;
                out.startFrame = program->totalFrames;
                if (segment.silent) {
                    out.silent = true;
                    out.frames = static_cast<std::int64_t>(keep.frames);
                } else {
                    const double duration =
                        std::max(
                            0.02,
                            segment.renderEndSeconds -
                                segment.renderStartSeconds
                        );
                    const auto rendered = static_cast<std::size_t>(
                        std::ceil(duration * kRate)
                    );
                    const std::size_t from =
                        std::min(keep.offsetFrames, rendered);
                    const std::size_t count =
                        std::min(keep.frames, rendered - from);
                    out.spc = segment.spc;
                    out.skipFrames = static_cast<std::int64_t>(from);
                    out.frames = static_cast<std::int64_t>(count);
                }
                if (out.frames == 0) {
                    continue;
                }
                program->totalFrames += out.frames;
                program->segments.push_back(std::move(out));
            }
        } else {
            // The full export image plays from its start, as renderPreviewFromAnalysis does.
            LiveSegment out;
            const double seconds =
                std::max(1.0, analysis.durationSeconds + 0.5);
            out.frames = static_cast<std::int64_t>(std::ceil(seconds * kRate));
            const auto* bytes =
                static_cast<const std::uint8_t*>(analysis.compiledSpcData.bytes);
            out.spc.assign(bytes, bytes + analysis.compiledSpcData.length);
            program->totalFrames = out.frames;
            program->segments.push_back(std::move(out));
        }
        if (program->totalFrames == 0) {
            throw std::runtime_error("No playable preview segments were produced");
        }
        return [[Midi2SpcLiveProgram alloc] initWithProgram:program];
    } catch (const std::exception& exception) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:11
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        [NSString stringWithUTF8String:
                            exception.what()]
                }];
        }
        return nil;
    }
}

+ (nullable NSData *)renderPreviewFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                error:(NSError **)error {
    return [self renderPreviewFromAnalysis:analysis
                              mutedVoices:0
                                    error:error];
}

+ (nullable NSData *)renderPreviewFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                   mutedVoices:(NSInteger)mutedVoices
                                         error:(NSError **)error {
    [self completeSpcDataForAnalysis:analysis];
    if (analysis.compiledSpcData.length != 0x10200) {
        try {
            midi2spc::OptimizerConfig config;
            {
                std::lock_guard lock(
                    previewRegistryMutex
                );
                const auto found =
                    previewOptimizerRegistry.find(
                        reinterpret_cast<
                            std::uintptr_t>(
                            (__bridge void*)
                                analysis
                        )
                    );
                if (found ==
                    previewOptimizerRegistry.end()) {
                    throw std::runtime_error(
                        "Preview settings for this "
                        "analysis are no longer available"
                    );
                }
                config = found->second;
            }
            const midi2spc::SongIR song =
                midi2spc::loadSongAsSongIR(
                    analysis.sourcePath.UTF8String,
                    config
                );
            std::vector<short> pcm;
            std::size_t segments = 0;
            appendAdaptivePreview(
                song,
                0,
                song.duration_ticks,
                config,
                pcm,
                segments,
                static_cast<std::uint8_t>(mutedVoices)
            );
            if (pcm.empty()) {
                throw std::runtime_error(
                    "No playable preview segments "
                    "were produced"
                );
            }
            return [NSData
                dataWithBytes:pcm.data()
                       length:
                    pcm.size() *
                    sizeof(short)];
        } catch (const std::exception& exception) {
            if (error != nil) {
                *error = [NSError
                    errorWithDomain:@"Midi2SpcBridge"
                    code:4
                    userInfo:@{
                        NSLocalizedDescriptionKey:
                            [NSString
                                stringWithUTF8String:
                                    exception
                                        .what()]
                    }];
            }
            return nil;
        }
    }

    SNES_SPC *emulator = spc_new();
    if (emulator == nullptr) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:5
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        @"Unable to allocate the SPC preview emulator."
                }];
        }
        return nil;
    }

    const char *loadError = spc_load_spc(
        emulator,
        analysis.compiledSpcData.bytes,
        static_cast<long>(analysis.compiledSpcData.length)
    );
    if (loadError != nullptr) {
        spc_delete(emulator);
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:6
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        [NSString stringWithUTF8String:loadError]
                }];
        }
        return nil;
    }
    spc_clear_echo(emulator);
    if (mutedVoices != 0) {
        spc_mute_voices(emulator, static_cast<int>(mutedVoices));
    }

    const double durationSeconds =
        std::max(
            1.0,
            analysis.durationSeconds + 0.5
        );
    const int sampleCount =
        static_cast<int>(
            std::ceil(
                durationSeconds *
                spc_sample_rate
            )
        ) * 2;
    std::vector<short> pcm(
        static_cast<std::size_t>(sampleCount)
    );
    const char *playError =
        spc_play(emulator, sampleCount, pcm.data());
    spc_delete(emulator);
    if (playError != nullptr) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:7
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        [NSString stringWithUTF8String:playError]
                }];
        }
        return nil;
    }

    return [NSData dataWithBytes:pcm.data()
                          length:pcm.size() * sizeof(short)];
}

+ (nullable NSData *)renderOriginalTrackerFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                                 error:
        (NSError **)error {
    try {
        const std::vector<std::int16_t> pcm =
            midi2spc::renderTrackerOriginal(
                analysis.sourcePath.UTF8String,
                32'000
            );
        if (pcm.empty()) {
            throw std::runtime_error(
                "The module has no audio to play."
            );
        }
        return [NSData
            dataWithBytes:pcm.data()
                   length:pcm.size() * sizeof(std::int16_t)];
    } catch (const std::exception& exception) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:9
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        [NSString stringWithUTF8String:
                            exception.what()]
                }];
        }
        return nil;
    }
}

+ (BOOL)mp3EncoderAvailable {
    return midi2spc::audio::mp3EncoderAvailable();
}

+ (BOOL)writeAudioToURL:(NSURL *)url
                    pcm:(NSData *)pcm
                 format:(NSString *)format
                  error:(NSError **)error {
    try {
        // Stereo 16-bit frames at the 32 kHz rate every render uses.
        constexpr int kSampleRate = 32'000;
        constexpr int kMp3KilobitsPerSecond = 256;
        const std::size_t count = pcm.length / sizeof(std::int16_t);
        std::vector<std::int16_t> samples(count);
        std::memcpy(
            samples.data(),
            pcm.bytes,
            count * sizeof(std::int16_t)
        );
        const std::string path = url.path.UTF8String;
        if ([format isEqualToString:@"mp3"]) {
            midi2spc::audio::writeMp3(
                path,
                samples,
                kSampleRate,
                kMp3KilobitsPerSecond
            );
        } else {
            midi2spc::audio::writeWav(path, samples, kSampleRate);
        }
        return YES;
    } catch (const std::exception& exception) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:10
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        [NSString stringWithUTF8String:
                            exception.what()]
                }];
        }
        return NO;
    }
}

+ (nullable NSData *)renderOriginalPreviewFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                       trackIndex:
        (nullable NSNumber *)trackIndex
                                            error:
        (NSError **)error {
    try {
        if (analysis.soundFontPath.length == 0) {
            throw std::runtime_error(
                "Load a SoundFont before using Original SF2 preview."
            );
        }
        midi2spc::SongIR previewSong =
            loadSongForAnalysis(analysis);
        std::vector<std::int8_t> overrides(
            previewSong.tracks.size(),
            0
        );
        for (NSNumber *index in
             analysis.previewForcedDrumTrackIndices) {
            const std::size_t value =
                static_cast<std::size_t>(
                    std::max<NSInteger>(
                        0,
                        index.integerValue
                    )
                );
            if (value < overrides.size()) {
                overrides[value] = 1;
            }
        }
        for (NSNumber *index in
             analysis.previewForcedMelodicTrackIndices) {
            const std::size_t value =
                static_cast<std::size_t>(
                    std::max<NSInteger>(
                        0,
                        index.integerValue
                    )
                );
            if (value < overrides.size()) {
                overrides[value] = -1;
            }
        }
        previewSong =
            midi2spc::DrumDetector::detect(
                previewSong,
                overrides
            );
        const std::set<NSInteger> disabled(
            analysis
                .previewDisabledTrackIndices
                .count > 0
            ? [&] {
                  std::set<NSInteger> values;
                  for (NSNumber *value in
                       analysis
                           .previewDisabledTrackIndices) {
                      values.insert(
                          value.integerValue
                      );
                  }
                  return values;
              }()
            : std::set<NSInteger>{}
        );
        const std::set<int> mutedDrumNotes(
            [&] {
                std::set<int> values;
                for (NSNumber *value in
                     analysis
                         .previewMutedDrumNotes) {
                    values.insert(
                        static_cast<int>(
                            value.integerValue
                        )
                    );
                }
                return values;
            }()
        );
        if (trackIndex == nil) {
            std::erase_if(
                previewSong.tracks,
                [&](const midi2spc::Track& track) {
                    return disabled.contains(
                        track.index
                    );
                }
            );
        }
        for (midi2spc::Track& track :
             previewSong.tracks) {
            std::erase_if(
                track.notes,
                [&](const midi2spc::Note& note) {
                    return note.is_percussion
                        ? analysis.previewDisablePercussionNotes || mutedDrumNotes.contains(note.pitch)
                        : analysis.previewDisableMelodicNotes;
                }
            );
        }
        std::erase_if(
            previewSong.controller_events,
            [&](const midi2spc::ControllerEvent&
                    event) {
                NSString *trackKey =
                    [NSString stringWithFormat:
                        @"%d",
                     event.track];
                NSArray<NSNumber *> *disabled =
                    analysis
                        .previewDisabledTrackEffects[
                            trackKey
                        ];
                if (disabled == nil) {
                    return false;
                }
                const NSInteger effectId =
                    event.pitchBend
                        ? 128
                        : event.controller;
                for (NSNumber *value in disabled) {
                    if (value.integerValue ==
                        effectId) {
                        return true;
                    }
                }
                return false;
            }
        );
        std::erase_if(
            previewSong.sustain_spans,
            [&](const midi2spc::SustainSpan&
                    span) {
                NSString *trackKey =
                    [NSString stringWithFormat:
                        @"%d",
                     span.track];
                NSArray<NSNumber *> *disabled =
                    analysis
                        .previewDisabledTrackEffects[
                            trackKey
                        ];
                if (disabled == nil) {
                    return false;
                }
                for (NSNumber *value in disabled) {
                    if (value.integerValue == 64) {
                        return true;
                    }
                }
                return false;
            }
        );

        midi2spc::SoundFontBank bank(
            analysis.soundFontPath.UTF8String
        );
        const std::optional<int> onlyTrack =
            trackIndex == nil
                ? std::nullopt
                : std::optional<int>(
                    static_cast<int>(
                        trackIndex.integerValue
                    )
                );
        const midi2spc::Sf2PreviewPcm preview =
            midi2spc::Sf2MidiPreviewRenderer::render(
                bank,
                previewSong,
                32'000,
                onlyTrack
            );
        return [NSData dataWithBytes:
            preview.interleavedStereo.data()
                              length:
            preview.interleavedStereo.size() *
            sizeof(std::int16_t)];
    } catch (const std::exception& exception) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:8
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        [NSString stringWithUTF8String:
                            exception.what()]
                }];
        }
        return nil;
    }
}

+ (nullable NSData *)renderMidiNotePreviewFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                           trackIndex:
        (NSInteger)trackIndex
                                             midiNote:
        (NSInteger)midiNote
                                                error:
        (NSError **)error {
    try {
        if (analysis.soundFontPath.length == 0) {
            throw std::runtime_error(
                "Load a SoundFont to audition original MIDI notes"
            );
        }
        midi2spc::SongIR original =
            loadSongForAnalysis(analysis);
        const midi2spc::Track* sourceTrack =
            nullptr;
        for (const midi2spc::Track& track :
             original.tracks) {
            if (track.index == trackIndex) {
                sourceTrack = &track;
                break;
            }
        }
        if (sourceTrack == nullptr ||
            sourceTrack->notes.empty()) {
            throw std::runtime_error(
                "The selected track has no MIDI notes"
            );
        }
        midi2spc::SongIR snippet = original;
        snippet.tracks.clear();
        snippet.controller_events.clear();
        snippet.sustain_spans.clear();
        snippet.tempo_events = {{0, 120.0}};
        snippet.duration_ticks = 480;
        midi2spc::Track track = *sourceTrack;
        track.notes.clear();
        const midi2spc::Note& sourceNote =
            sourceTrack->notes[
                std::min(
                    sourceTrack->notes.size() / 2,
                    sourceTrack->notes.size() - 1
                )
            ];
        midi2spc::Note note = sourceNote;
        note.start_tick = 0;
        note.duration_ticks = 360;
        if (midiNote >= 0) {
            note.pitch =
                std::clamp(
                    static_cast<int>(midiNote),
                    0,
                    127
                );
        }
        if (sourceTrack->isDrumTrack) {
            note.channel = 9;
            note.gm_program = 0;
            note.is_percussion = true;
            track.channels = {9};
            track.programs = {0};
            track.isDrumTrack = true;
        }
        track.notes.push_back(note);
        snippet.tracks.push_back(track);
        midi2spc::SoundFontBank bank(
            analysis.soundFontPath.UTF8String
        );
        const midi2spc::Sf2PreviewPcm preview =
            midi2spc::Sf2MidiPreviewRenderer::render(
                bank,
                snippet,
                32'000
            );
        return [NSData
            dataWithBytes:
                preview.interleavedStereo.data()
                   length:
                preview.interleavedStereo.size() *
                sizeof(std::int16_t)];
    } catch (const std::exception& exception) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:14
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        [NSString
                            stringWithUTF8String:
                                exception.what()]
                }];
        }
        return nil;
    }
}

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
        (NSError **)error {
    try {
        if (samplePath.length == 0) {
            throw std::runtime_error(
                "Select a BRR sample before auditioning it"
            );
        }
        midi2spc::AllocatedScore score;
        score.song.ticks_per_quarter_note = 480;
        score.song.duration_ticks = 480;
        score.song.tempo_events.push_back({
            0,
            120.0
        });
        score.song.tracks.push_back({
            0,
            "BRR Audition",
            {}
        });
        midi2spc::AllocatedVoice voice;
        voice.trackIndex = 0;
        voice.startTick = 0;
        voice.durationTicks = 240;
        voice.pitch =
            std::clamp(
                static_cast<int>(midiNote),
                0,
                127
            );
        voice.velocity = 100;
        voice.isPercussion = percussion;
        voice.bundledSamplePath =
            samplePath.UTF8String;
        score.allocations.push_back(voice);
        midi2spc::OptimizerConfig config;
        config.enableSequenceCompression =
            false;
        config.useUniversalPlaceholderBrr =
            false;
        if (percussion) {
            config.drumOctaveOffsets[
                static_cast<int>(midiNote)
            ] = static_cast<int>(
                std::clamp<NSInteger>(
                    octaveOffset,
                    -4,
                    4
                )
            );
        }
        const midi2spc::SpcCompilationResult
            result =
                midi2spc::SpcCompiler(
                    config,
                    bundledSampleBank()
                ).compile(score);
        if (!result.validSpcImage) {
            throw std::runtime_error(
                result.blockers.empty()
                    ? "The BRR audition did not compile"
                    : result.blockers.front()
            );
        }
        const std::vector<short> pcm =
            renderSpcImage(
                result.data,
                0.8
            );
        return [NSData
            dataWithBytes:pcm.data()
                   length:
                pcm.size() *
                sizeof(short)];
    } catch (const std::exception& exception) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:15
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        [NSString
                            stringWithUTF8String:
                                exception.what()]
                }];
        }
        return nil;
    }
}

+ (nullable NSData *)renderSoundFontRowNotePreviewFromAnalysis:(Midi2SpcAnalysis *)analysis rowKey:(NSString *)rowKey midiNote:(NSInteger)midiNote {
    try {
        if (analysis.soundFontPath.length == 0 ||
            analysis.sourcePath.length == 0 ||
            rowKey.length == 0) {
            return nil;
        }
        const bool drum = [rowKey hasPrefix:@"drum:"];
        const bool track = [rowKey hasPrefix:@"track:"];
        if (!drum && !track) {
            return nil;
        }
        const NSInteger rowNumber =
            [rowKey substringFromIndex:(drum ? 5 : 6)].integerValue;

        // Only a row that has SoundFont samples in the export is auditioned.
        bool hasSample = false;
        if (drum) {
            for (Midi2SpcDrumPieceUsage *piece in analysis.drumKit) {
                if (piece.noteNumber == rowNumber &&
                    piece.soundFontSampleCount > 0) {
                    hasSample = true;
                }
            }
        } else {
            for (Midi2SpcTrackSummary *summary in analysis.tracks) {
                if (summary.trackIndex == rowNumber &&
                    summary.soundFontSampleCount > 0) {
                    hasSample = true;
                }
            }
        }
        if (!hasSample) {
            return nil;
        }

        // The note supplies the program and bank the row's zones come from.
        const midi2spc::SongIR song = loadSongForAnalysis(analysis);
        const midi2spc::Note *template_note = nullptr;
        int templateTrack = 0;
        for (const midi2spc::Track &source : song.tracks) {
            for (const midi2spc::Note &note : source.notes) {
                const bool matches = drum
                    ? note.is_percussion && note.pitch == rowNumber
                    : source.index == rowNumber;
                if (matches && template_note == nullptr) {
                    template_note = &note;
                    templateTrack = source.index;
                }
            }
        }
        if (template_note == nullptr) {
            return nil;
        }

        // One note at the requested key, compiled the way the export compiles
        // its voices, so the zone, root, tuning and stored rate match.
        midi2spc::AllocatedScore score;
        score.song.ticks_per_quarter_note = 480;
        score.song.duration_ticks = 480;
        score.song.tempo_events.push_back({0, 120.0});
        midi2spc::AllocatedVoice voice;
        voice.trackIndex = templateTrack;
        voice.startTick = 0;
        voice.durationTicks = 360;
        voice.pitch = std::clamp(static_cast<int>(midiNote), 0, 127);
        voice.velocity = 100;
        voice.priorityWeight = 100;
        voice.gmProgram = template_note->gm_program;
        voice.gmBank = template_note->gm_bank;
        voice.isPercussion = drum;
        voice.channel = drum ? 9 : 0;
        score.allocations.push_back(voice);

        midi2spc::OptimizerConfig config;
        config.soundFontPath = analysis.soundFontPath.UTF8String;
        config.useSoundFontForSpc = true;
        config.enableSequenceCompression = false;
        config.useUniversalPlaceholderBrr = false;
        const midi2spc::SpcCompilationResult result =
            midi2spc::SpcCompiler(config).compile(score);
        if (!result.validSpcImage) {
            return nil;
        }
        const std::vector<short> pcm = renderSpcImage(result.data, 0.8);
        return [NSData
            dataWithBytes:pcm.data()
                   length:pcm.size() * sizeof(short)];
    } catch (const std::exception &) {
        return nil;
    }
}

+ (nullable NSData *)renderSplitPreviewFromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                            partIndex:
        (NSInteger)partIndex
                                                error:
        (NSError **)error {
    [self completeSpcDataForAnalysis:analysis];
    Midi2SpcSplitPart *selectedPart = nil;
    for (Midi2SpcSplitPart *part in
         analysis.splitParts) {
        if (part.partIndex == partIndex) {
            selectedPart = part;
            break;
        }
    }
    if (selectedPart == nil) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:10
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        @"This split part has no playable SPC image."
                }];
        }
        return nil;
    }
    if (selectedPart.compiledSpcData.length !=
        0x10200) {
        try {
            midi2spc::OptimizerConfig config;
            {
                std::lock_guard lock(
                    previewRegistryMutex
                );
                const auto found =
                    previewOptimizerRegistry.find(
                        reinterpret_cast<
                            std::uintptr_t>(
                            (__bridge void*)
                                analysis
                        )
                    );
                if (found ==
                    previewOptimizerRegistry.end()) {
                    throw std::runtime_error(
                        "Preview settings are unavailable"
                    );
                }
                config = found->second;
            }
            const midi2spc::SongIR song =
                midi2spc::loadSongAsSongIR(
                    analysis.sourcePath.UTF8String,
                    config
                );
            std::vector<short> pcm;
            std::size_t segments = 0;
            appendAdaptivePreview(
                song,
                static_cast<std::int64_t>(
                    selectedPart.startTick
                ),
                static_cast<std::int64_t>(
                    selectedPart.endTick
                ),
                config,
                pcm,
                segments
            );
            return [NSData
                dataWithBytes:pcm.data()
                       length:
                    pcm.size() *
                    sizeof(short)];
        } catch (const std::exception& exception) {
            if (error != nil) {
                *error = [NSError
                    errorWithDomain:@"Midi2SpcBridge"
                    code:10
                    userInfo:@{
                        NSLocalizedDescriptionKey:
                            [NSString
                                stringWithUTF8String:
                                    exception.what()]
                    }];
            }
            return nil;
        }
    }

    SNES_SPC *emulator = spc_new();
    if (emulator == nullptr) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:11
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        @"Unable to allocate the SPC preview emulator."
                }];
        }
        return nil;
    }
    const char *loadError =
        spc_load_spc(
            emulator,
            selectedPart.compiledSpcData.bytes,
            static_cast<long>(
                selectedPart.compiledSpcData.length
            )
        );
    if (loadError != nullptr) {
        spc_delete(emulator);
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:12
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        [NSString stringWithUTF8String:
                            loadError]
                }];
        }
        return nil;
    }
    spc_clear_echo(emulator);
    const double seconds =
        std::max(
            1.0,
            selectedPart.endSeconds -
                selectedPart.startSeconds +
                0.5
        );
    const int sampleCount =
        static_cast<int>(
            std::ceil(
                seconds * spc_sample_rate
            )
        ) * 2;
    std::vector<short> pcm(
        static_cast<std::size_t>(sampleCount)
    );
    const char *playError =
        spc_play(
            emulator,
            sampleCount,
            pcm.data()
        );
    spc_delete(emulator);
    if (playError != nullptr) {
        if (error != nil) {
            *error = [NSError
                errorWithDomain:@"Midi2SpcBridge"
                code:13
                userInfo:@{
                    NSLocalizedDescriptionKey:
                        [NSString stringWithUTF8String:
                            playError]
                }];
        }
        return nil;
    }
    return [NSData
        dataWithBytes:pcm.data()
               length:
        pcm.size() * sizeof(short)];
}

+ (NSArray<NSString *> *)mergeWarningsForAnalysis:
        (Midi2SpcAnalysis *)analysis
                                      trackIndices:
        (NSArray<NSNumber *> *)trackIndices {
    try {
        midi2spc::SongIR song =
            loadSongForAnalysis(analysis);
        std::vector<int> indices;
        for (NSNumber *index in trackIndices) {
            indices.push_back(
                static_cast<int>(
                    index.integerValue
                )
            );
        }
        NSMutableArray<NSString *> *result =
            [[NSMutableArray alloc] init];
        for (const std::string& warning :
             midi2spc::trackMergeConflictWarnings(
                 song,
                 indices
             )) {
            [result addObject:
                [[NSString alloc]
                    initWithUTF8String:
                        warning.c_str()]];
        }
        return result;
    } catch (...) {
        return @[
            @"Unable to inspect the selected tracks; "
            @"automation and channel data may be lost."
        ];
    }
}

+ (nullable NSArray<NSURL *> *)exportSplitSPCsToDirectory:
        (NSURL *)directory
                                             fromAnalysis:
        (Midi2SpcAnalysis *)analysis
                                                     error:
        (NSError **)error {
    [self completeSpcDataForAnalysis:analysis];
    NSFileManager *manager =
        [NSFileManager defaultManager];
    NSMutableArray<NSURL *> *written =
        [[NSMutableArray alloc] init];
    const NSString *baseName =
        [[analysis.sourcePath.lastPathComponent
            stringByDeletingPathExtension]
                stringByAppendingString:@"_part_"];
    for (Midi2SpcSplitPart *part in
         analysis.splitParts) {
        if (!part.canExportSpc ||
            part.compiledSpcData.length != 0x10200) {
            if (error != nil) {
                *error = [NSError
                    errorWithDomain:@"Midi2SpcBridge"
                    code:9
                    userInfo:@{
                        NSLocalizedDescriptionKey:
                            [NSString
                                stringWithFormat:
                                    @"Part %ld is still over budget.",
                                (long)part.partIndex]
                    }];
            }
            return nil;
        }
        NSString *name =
            [NSString stringWithFormat:
                @"%@%02ld.spc",
                baseName,
                (long)part.partIndex];
        NSURL *destination =
            [directory URLByAppendingPathComponent:
                name];
        if (![part.compiledSpcData
                writeToURL:destination
                  options:NSDataWritingAtomic
                    error:error]) {
            return nil;
        }
        [written addObject:destination];
    }
    (void)manager;
    return written;
}

+ (NSArray<NSDictionary<NSString *, id> *> *)proceduralPrograms {
    NSMutableArray<NSDictionary<NSString *, id> *> *programs =
        [NSMutableArray array];
    for (const midi2spc::ProceduralProgram &program :
         midi2spc::proceduralPrograms()) {
        [programs addObject:@{
            @"gm": @(program.gmProgram),
            @"name": [NSString stringWithUTF8String:program.name.c_str()],
            @"wave": [NSString stringWithUTF8String:program.wave.c_str()],
            @"echo": @(program.echo),
            @"vibratoHz": @(program.vibratoHz),
            @"releaseGain": @(program.releaseGain),
        }];
    }
    return programs;
}

+ (void)resetEngineState {
    midi2spc::clearSoundFontExtractionCache();
    std::lock_guard lock(previewRegistryMutex);
    previewOptimizerRegistry.clear();
    previewSongRegistry.clear();
}

@end

@implementation Midi2SpcSoundFontConverterOptions
- (instancetype)init {
    self = [super init];
    if (self != nil) {
        _melodicRateCap = 32000;
        _percussionRateCap = 32000;
        _velocityLevels = 3;
        _workers = 0;
        _overwrite = NO;
    }
    return self;
}
@end

@interface Midi2SpcSoundFontConversionResult ()
@property(nonatomic, copy) NSString *cacheDirectory;
@property(nonatomic) NSInteger entries;
@property(nonatomic) NSInteger written;
@property(nonatomic) NSInteger reused;
@property(nonatomic) unsigned long long bytes;
@property(nonatomic) double seconds;
@property(nonatomic) BOOL cancelled;
@end

@implementation Midi2SpcSoundFontConversionResult
@end

@interface Midi2SpcSoundFontSongConversionResult ()
@property(nonatomic) NSInteger entriesConverted;
@property(nonatomic) NSInteger entriesAlreadyCached;
@property(nonatomic) unsigned long long bytesWritten;
@property(nonatomic) BOOL cancelled;
@property(nonatomic) double seconds;
@end

@implementation Midi2SpcSoundFontSongConversionResult
@end

namespace {
std::atomic<bool> gSoundFontCancel{false};

NSError *converterError(NSString *message) {
    return [NSError errorWithDomain:@"Midi2SpcBridge"
                               code:20
                           userInfo:@{NSLocalizedDescriptionKey: message}];
}
}

@implementation Midi2SpcBridge (SoundFontConverter)

+ (nullable Midi2SpcSoundFontConversionResult *)
    convertSoundFontAtPath:(NSString *)path
                 cacheRoot:(NSString *)cacheRoot
                   options:(Midi2SpcSoundFontConverterOptions *)options
                  progress:(void (^)(NSInteger done, NSInteger total))progress
                     error:(NSError **)error {
    gSoundFontCancel = false;
    try {
        const midi2spc::SoundFontBank bank(path.UTF8String);
        midi2spc::SoundFontConversionOptions coreOptions;
        coreOptions.melodicRateCap = static_cast<int>(
            std::clamp<NSInteger>(options.melodicRateCap, 4000, 32000));
        coreOptions.percussionRateCap = static_cast<int>(
            std::clamp<NSInteger>(options.percussionRateCap, 4000, 32000));
        coreOptions.velocityLevels =
            options.velocityLevels >= 8 ? 8 : 3;
        coreOptions.workers = static_cast<int>(
            std::clamp<NSInteger>(options.workers, 0, 16));
        coreOptions.overwrite = options.overwrite;
        const midi2spc::SoundFontConversionSummary summary =
            midi2spc::convertSoundFont(
                bank,
                cacheRoot.UTF8String,
                coreOptions,
                [progress](const midi2spc::SoundFontConversionProgress& state) {
                    if (progress != nil) {
                        progress(static_cast<NSInteger>(state.done),
                                 static_cast<NSInteger>(state.total));
                    }
                },
                &gSoundFontCancel
            );
        Midi2SpcSoundFontConversionResult *result =
            [[Midi2SpcSoundFontConversionResult alloc] init];
        result.cacheDirectory =
            [NSString stringWithUTF8String:summary.directory.string().c_str()];
        result.entries = static_cast<NSInteger>(summary.entries);
        result.written = static_cast<NSInteger>(summary.written);
        result.reused = static_cast<NSInteger>(summary.reused);
        result.bytes = static_cast<unsigned long long>(summary.bytes);
        result.seconds = summary.seconds;
        result.cancelled = summary.cancelled;
        return result;
    } catch (const std::exception& exception) {
        if (error != nil) {
            *error = converterError(
                [NSString stringWithUTF8String:exception.what()]);
        }
        return nil;
    }
}

+ (void)cancelSoundFontConversion {
    gSoundFontCancel = true;
}

+ (NSInteger)cachedEntryCountForSoundFontAtPath:(NSString *)path
                                      cacheRoot:(NSString *)cacheRoot {
    const midi2spc::SoundFontCache cache(
        cacheRoot.UTF8String,
        midi2spc::soundFontContentKey(path.UTF8String)
    );
    NSInteger count = 0;
    std::error_code error;
    for (const auto& entry :
         std::filesystem::directory_iterator(cache.directory(), error)) {
        count += entry.path().extension() == ".brr" ? 1 : 0;
    }
    return count;
}

+ (unsigned long long)cachedBytesForSoundFontAtPath:(NSString *)path
                                          cacheRoot:(NSString *)cacheRoot {
    const midi2spc::SoundFontCache cache(
        cacheRoot.UTF8String,
        midi2spc::soundFontContentKey(path.UTF8String)
    );
    unsigned long long bytes = 0;
    std::error_code error;
    for (const auto& entry :
         std::filesystem::directory_iterator(cache.directory(), error)) {
        if (entry.path().extension() == ".brr") {
            bytes += entry.file_size(error);
        }
    }
    return bytes;
}

+ (nullable Midi2SpcSoundFontSongConversionResult *)
    convertSongSoundFontSamplesForPath:(NSString *)midiPath
                       optimizerConfig:(Midi2SpcOptimizerConfig *)config
                             cacheRoot:(NSString *)cacheRoot
                           rowProgress:(void (^)(NSString *rowKey, double fraction))progress
                                 error:(NSError **)error {
    gSoundFontCancel = false;
    const auto started = std::chrono::steady_clock::now();
    SongConversionRun run;
    run.cacheRoot = cacheRoot.UTF8String;

    // Shared by the compile and the worker threads that report samples. The
    // progress block runs under the lock, so rows are reported in order.
    std::mutex progressMutex;
    std::vector<std::string> rowKeys;
    std::vector<std::size_t> rowTotals;
    std::vector<std::size_t> rowDone;
    std::map<std::size_t, std::vector<std::size_t>> groupRows;
    std::set<std::size_t> readyGroups;
    NSInteger converted = 0;
    NSInteger alreadyCached = 0;
    unsigned long long bytesWritten = 0;
    const auto reportRow = [&](std::size_t row) {
        if (progress == nil) {
            return;
        }
        const double fraction =
            rowTotals[row] == 0
                ? 1.0
                : static_cast<double>(rowDone[row]) /
                      static_cast<double>(rowTotals[row]);
        progress([NSString stringWithUTF8String:rowKeys[row].c_str()],
                 fraction);
    };
    run.hooks.planned =
        [&](const std::vector<midi2spc::SoundFontRowPlan>& rows) {
            std::lock_guard lock(progressMutex);
            for (const midi2spc::SoundFontRowPlan& plan : rows) {
                const std::size_t row = rowKeys.size();
                rowKeys.push_back(
                    plan.drum
                        ? "drum:" + std::to_string(plan.midiNote)
                        : "track:" + std::to_string(plan.trackIndex));
                rowTotals.push_back(plan.sampleGroups.size());
                rowDone.push_back(0);
                for (const std::size_t group : plan.sampleGroups) {
                    groupRows[group].push_back(row);
                }
                reportRow(row);
            }
        };
    run.hooks.sampleReady = [&](std::size_t group,
                                bool fromCache,
                                std::size_t bytesStored) {
        std::lock_guard lock(progressMutex);
        bytesWritten += bytesStored;
        // A group counts once, even if more than one sample reports it.
        if (!readyGroups.insert(group).second) {
            return;
        }
        if (fromCache) {
            ++alreadyCached;
        } else {
            ++converted;
        }
        const auto rows = groupRows.find(group);
        if (rows == groupRows.end()) {
            return;
        }
        for (const std::size_t row : rows->second) {
            ++rowDone[row];
            reportRow(row);
        }
    };
    run.hooks.cancel = &gSoundFontCancel;

    Midi2SpcAnalysis *analysis =
        [self analyzeMIDIAtPath:midiPath
                optimizerConfig:config
                     conversion:&run
                          error:error];
    if (analysis == nil) {
        return nil;
    }
    Midi2SpcSoundFontSongConversionResult *result =
        [[Midi2SpcSoundFontSongConversionResult alloc] init];
    {
        std::lock_guard lock(progressMutex);
        result.entriesConverted = converted;
        result.entriesAlreadyCached = alreadyCached;
        result.bytesWritten = bytesWritten;
    }
    result.cancelled = run.spc.cancelled;
    result.seconds = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - started
    ).count();
    return result;
}

@end

// MARK: - BRRPreview exchange

@interface Midi2SpcExchangeSample ()
@property(nonatomic) NSInteger sampleRate;
@property(nonatomic) NSInteger rootKey;
@property(nonatomic) NSInteger loopStart;
@property(nonatomic) NSInteger frameCount;
@end

@implementation Midi2SpcExchangeSample
@end

namespace {

// A canonical 44-byte WAV header followed by 16-bit mono PCM, little-endian.
NSData *MonoWavData(const std::vector<std::int16_t> &pcm, int sampleRate) {
    const auto dataBytes = static_cast<std::uint32_t>(pcm.size() * sizeof(std::int16_t));
    NSMutableData *data = [NSMutableData dataWithCapacity:44 + dataBytes];
    auto put32 = [&](std::uint32_t value) {
        const std::uint8_t bytes[4] = {
            static_cast<std::uint8_t>(value & 0xFF),
            static_cast<std::uint8_t>((value >> 8) & 0xFF),
            static_cast<std::uint8_t>((value >> 16) & 0xFF),
            static_cast<std::uint8_t>((value >> 24) & 0xFF),
        };
        [data appendBytes:bytes length:4];
    };
    auto put16 = [&](std::uint16_t value) {
        const std::uint8_t bytes[2] = {
            static_cast<std::uint8_t>(value & 0xFF),
            static_cast<std::uint8_t>(value >> 8),
        };
        [data appendBytes:bytes length:2];
    };
    [data appendBytes:"RIFF" length:4];
    put32(36 + dataBytes);
    [data appendBytes:"WAVE" length:4];
    [data appendBytes:"fmt " length:4];
    put32(16);
    put16(1);
    put16(1);
    put32(static_cast<std::uint32_t>(sampleRate));
    put32(static_cast<std::uint32_t>(sampleRate) * 2);
    put16(2);
    put16(16);
    [data appendBytes:"data" length:4];
    put32(dataBytes);
    [data appendBytes:pcm.data() length:dataBytes];
    return data;
}

}  // namespace

@implementation Midi2SpcBridge (SamplePeaks)

+ (nullable NSArray<NSNumber *> *)waveformPeaksForSamplePath:(NSString *)path
                                                       count:(NSInteger)count {
    if (path.length == 0 || count <= 0) {
        return nil;
    }
    std::vector<std::int16_t> pcm;
    try {
        if ([path.pathExtension.lowercaseString isEqualToString:@"brr"]) {
            NSData *data = [NSData dataWithContentsOfFile:path];
            if (data == nil) {
                return nil;
            }
            std::vector<std::uint8_t> bytes(
                static_cast<const std::uint8_t *>(data.bytes),
                static_cast<const std::uint8_t *>(data.bytes) + data.length);
            // BRRPreview files start with a 2-byte loop offset when their size is 2 mod 9.
            if (bytes.size() % 9 == 2) {
                bytes.erase(bytes.begin(), bytes.begin() + 2);
            }
            pcm = midi2spc::decodeBrrSamples(bytes);
        } else {
            pcm = midi2spc::WavCodec::readMono(path.UTF8String).samples;
        }
    } catch (const std::exception &) {
        return nil;
    }
    if (pcm.empty()) {
        return nil;
    }
    NSMutableArray<NSNumber *> *peaks = [[NSMutableArray alloc] initWithCapacity:count];
    const auto total = static_cast<std::size_t>(pcm.size());
    for (NSInteger bucket = 0; bucket < count; ++bucket) {
        const auto first = total * static_cast<std::size_t>(bucket) / static_cast<std::size_t>(count);
        const auto last = std::max(first + 1,
            total * static_cast<std::size_t>(bucket + 1) / static_cast<std::size_t>(count));
        int peak = 0;
        for (std::size_t i = first; i < std::min(last, total); ++i) {
            peak = std::max(peak, std::abs(static_cast<int>(pcm[i])));
        }
        [peaks addObject:@(peak / 32768.0)];
    }
    return peaks;
}

@end

@implementation Midi2SpcBridge (BRRPreviewExchange)

+ (nullable Midi2SpcExchangeSample *)
    writeSoundFontSampleForRowKey:(NSString *)rowKey
                         analysis:(Midi2SpcAnalysis *)analysis
                        toWAVPath:(NSString *)path
                            error:(NSError **)error {
    auto fail = [&](NSString *message) -> Midi2SpcExchangeSample * {
        if (error) {
            *error = [NSError errorWithDomain:@"Midi2Spc"
                                         code:1
                                     userInfo:@{NSLocalizedDescriptionKey: message}];
        }
        return nil;
    };
    if (analysis.soundFontPath.length == 0 || analysis.sourcePath.length == 0) {
        return fail(@"No SoundFont or MIDI file is loaded.");
    }
    const bool drum = [rowKey hasPrefix:@"drum:"];
    const bool track = [rowKey hasPrefix:@"track:"];
    if (!drum && !track) {
        return fail(@"Unknown row.");
    }
    const NSInteger row = [rowKey substringFromIndex:(drum ? 5 : 6)].integerValue;

    // A track plays its representative note; a drum plays its own note number.
    NSInteger key = row;
    if (track) {
        for (Midi2SpcTrackSummary *summary in analysis.tracks) {
            if (summary.trackIndex == row && summary.soundFontSampleCount > 0) {
                key = summary.representativeMidiNote;
            }
        }
    }

    const midi2spc::SongIR song = loadSongForAnalysis(analysis);
    const midi2spc::Note *templateNote = nullptr;
    for (const midi2spc::Track &source : song.tracks) {
        for (const midi2spc::Note &note : source.notes) {
            const bool matches = drum ? (note.is_percussion && note.pitch == row)
                                      : (source.index == row);
            if (matches && templateNote == nullptr) {
                templateNote = &note;
            }
        }
    }
    if (templateNote == nullptr) {
        return fail(@"The MIDI file has no notes for this row.");
    }

    const auto bank = midi2spc::cachedSoundFont(analysis.soundFontPath.UTF8String);
    if (!bank) {
        return fail(@"The SoundFont couldn't be read.");
    }
    const auto layers = midi2spc::soundFontNoteLayers(
        *bank, drum, templateNote->gm_bank, templateNote->gm_program, static_cast<int>(key), 100);
    if (layers.empty()) {
        return fail(@"No SoundFont zone covers this row's note.");
    }

    // One zone is exported, its audio exactly as the SoundFont stores it.
    const midi2spc::Sf2SampleSpan span = layers.front().span;
    const std::vector<std::int16_t> pcm = bank->spanPcm(span);
    if (pcm.empty()) {
        return fail(@"The SoundFont zone has no sample data.");
    }
    const std::int64_t relativeLoop = static_cast<std::int64_t>(span.loopStart) - span.start;
    const bool loops = span.loopEnd > span.loopStart && relativeLoop >= 0
        && relativeLoop < static_cast<std::int64_t>(pcm.size());

    NSData *wav = MonoWavData(pcm, span.sourceRate);
    if (![wav writeToFile:path options:NSDataWritingAtomic error:error]) {
        return nil;
    }

    Midi2SpcExchangeSample *result = [[Midi2SpcExchangeSample alloc] init];
    result.sampleRate = span.sourceRate;
    result.rootKey = span.rootKey;
    result.loopStart = loops ? static_cast<NSInteger>(relativeLoop) : -1;
    result.frameCount = static_cast<NSInteger>(pcm.size());
    return result;
}

+ (NSInteger)brrRootPitchForPath:(NSString *)path error:(NSError **)error {
    try {
        return midi2spc::readBrrFile(path.UTF8String).basePitch;
    } catch (const std::exception &exception) {
        if (error != nullptr) {
            *error = [NSError errorWithDomain:@"Midi2Spc"
                                         code:1
                                     userInfo:@{NSLocalizedDescriptionKey: @(exception.what())}];
        }
        return -1;
    }
}

@end

namespace {

NSString *stringFromUTF8(const std::string& text) {
    NSString *value = [NSString stringWithUTF8String:text.c_str()];
    return value ?: @"";
}

std::shared_ptr<const midi2spc::SoundFontBank> soundFontForCatalog(
    NSString *path,
    NSError **error
) {
    try {
        auto bank = midi2spc::cachedSoundFont(path.UTF8String);
        if (bank == nullptr && error != nullptr) {
            *error = [NSError errorWithDomain:@"Midi2Spc"
                                         code:1
                                     userInfo:@{NSLocalizedDescriptionKey: @"No SoundFont is selected."}];
        }
        return bank;
    } catch (const std::exception &exception) {
        if (error != nullptr) {
            *error = [NSError errorWithDomain:@"Midi2Spc"
                                         code:2
                                     userInfo:@{NSLocalizedDescriptionKey: stringFromUTF8(exception.what())}];
        }
        return nullptr;
    }
}

NSDictionary *soundFontSampleDictionary(
    const midi2spc::SoundFontBank &bank,
    int sampleIndex,
    int rootKey
) {
    const midi2spc::Sf2SampleHeader &header =
        bank.sampleHeaders()[static_cast<std::size_t>(sampleIndex)];
    return @{
        @"index": @(sampleIndex),
        @"name": stringFromUTF8(header.name),
        @"rootKey": @(rootKey),
        @"frames": @(static_cast<NSInteger>(header.end) -
                     static_cast<NSInteger>(header.start)),
        @"sampleRate": @(header.sampleRate),
        @"loops": @(header.loopStart < header.loopEnd),
    };
}

} // namespace

@implementation Midi2SpcBridge (SoundFontSamples)

+ (nullable NSArray<NSDictionary *> *)soundFontPresetCatalogForPath:(NSString *)soundFontPath
                                                              error:(NSError **)error {
    const auto bank = soundFontForCatalog(soundFontPath, error);
    if (bank == nullptr) {
        return nil;
    }
    NSMutableArray<NSDictionary *> *presets = [NSMutableArray array];
    for (const midi2spc::SoundFontPreset &preset : bank->presets()) {
        const std::vector<midi2spc::Sf2PresetSample> samples =
            bank->presetSamples(preset.bank, preset.program);
        if (samples.empty()) {
            continue;
        }
        NSMutableArray<NSDictionary *> *entries = [NSMutableArray arrayWithCapacity:samples.size()];
        for (const midi2spc::Sf2PresetSample &sample : samples) {
            [entries addObject:soundFontSampleDictionary(*bank, sample.sampleIndex, sample.rootKey)];
        }
        [presets addObject:@{
            @"bank": @(preset.bank),
            @"program": @(preset.program),
            @"name": stringFromUTF8(preset.name),
            @"samples": entries,
        }];
    }
    return presets;
}

+ (nullable NSNumber *)soundFontSampleFrequencyHzForPath:(NSString *)soundFontPath
                                             sampleIndex:(NSInteger)sampleIndex {
    const auto bank = soundFontForCatalog(soundFontPath, nullptr);
    if (bank == nullptr) {
        return nil;
    }
    const std::optional<double> hz =
        bank->sampleFundamentalHz(static_cast<int>(sampleIndex));
    return hz ? @(*hz) : nil;
}

+ (nullable NSDictionary *)soundFontSampleInfoForPath:(NSString *)soundFontPath
                                          sampleIndex:(NSInteger)sampleIndex {
    const auto bank = soundFontForCatalog(soundFontPath, nullptr);
    if (bank == nullptr || sampleIndex < 0 ||
        static_cast<std::size_t>(sampleIndex) >= bank->sampleHeaders().size()) {
        return nil;
    }
    const int index = static_cast<int>(sampleIndex);
    return soundFontSampleDictionary(
        *bank,
        index,
        bank->sampleHeaders()[static_cast<std::size_t>(index)].originalPitch
    );
}

@end

