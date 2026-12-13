#include "midi2spc/TrackerUnroller.h"

#include "TrackerEffects.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>

namespace midi2spc::tracker {
namespace {

constexpr double kDefaultBpm = 125.0;
constexpr double kMinBpm = 32.0;
constexpr double kMaxBpm = 255.0;
constexpr double kAmigaPeriodBase = 13696.0;
constexpr double kMinAmigaPeriod = 0.1;
// libxmp silences a channel whose Amiga period falls below this.
constexpr double kSilentAmigaPeriod = 0.25;
// libxmp's clamp range for linear periods (period.h: MIN_PERIOD_L, MAX_PERIOD_L).
constexpr double kMinLinearPeriod = 0.0;
constexpr double kMaxLinearPeriod = 7680.0;
// The S-DSP's pitch register runs to 0x3FFF, four times the 0x1000 base: 24
// semitones above the stored rate.
constexpr int kMaxPlayableSemitones = 24;
// libxmp's period for a key. Linear periods are 16 units per semitone, so one
// unit is 100 / 16 cents.
constexpr double kLinearCentsPerUnit = 6.25;
constexpr int kMaxKeyCode = 120;
constexpr int kMaxVolume = 64;
constexpr int kMaxPan = 255;
constexpr int kSkipOrder = 0xFE;
constexpr int kEnvelopeCenter = 32;
// Rows per compaction bar point. Bars start at pattern starts and every
// kBarRows rows, so a pattern repeat cuts into the same bars at any speed.
constexpr int kBarRows = 16;
constexpr int kFullEnvelope = 64;
constexpr int kPanCentre = 128;
constexpr int kFadeFull = 0x10000;
// The unroller's tick is a tracker tick, so one row is speed ticks long.
constexpr std::int64_t kRowKeyStride = 65536;
// Live voices allowed at once. IT's mixer has 256 virtual channels; past this
// the oldest background tail is cut, as IT does.
constexpr int kMaxAliveVoices = 256;

// libxmp's 64-entry sine table (src/lfo.c). Vibrato and tremolo waveforms are
// this table scaled by the LFO depth.
constexpr std::array<int, 64> kSineTable = {
      0,  24,  49,  74,  97, 120, 141, 161, 180, 197, 212, 224,
    235, 244, 250, 253, 255, 253, 250, 244, 235, 224, 212, 197,
    180, 161, 141, 120,  97,  74,  49,  24,   0, -24, -49, -74,
    -97,-120,-141,-161,-180,-197,-212,-224,-235,-244,-250,-253,
   -255,-253,-250,-244,-235,-224,-212,-197,-180,-161,-141,-120,
    -97, -74, -49, -24
};

int highNibble(int value) { return (value >> 4) & 0x0F; }
int lowNibble(int value) { return value & 0x0F; }
bool isNoteKey(int note) { return note >= 1 && note <= kMaxKeyCode; }

// Frame counts, set by the row's effects and used on each frame of the row.
struct RowPlan {
    int keyOffAt = -1;        // Kxx: frame of key-off
    int cutAt = -1;           // ECx: frame the volume drops to 0
    int delayAt = -1;         // EDx: frame the note starts
    int retrigEvery = 0;      // E9x / Qxy: retrigger interval
    int retrigVolume = 0;     // Qxy: volume change (high nibble)
};

// An LFO for vibrato or tremolo, as libxmp runs it per tick.
struct Lfo {
    int waveform = 0;   // 0 sine, 1 ramp, 2 square, 3 random (sine here)
    int depth = 0;
    int rate = 0;
    int phase = 0;      // 0..63
};

// One sounding note. A voice keeps playing after its pattern channel moves on
// (NNA Continue), so its effects and envelopes run on its own.
struct Voice {
    bool alive = true;
    bool endEmitted = false;   // a NoteOff, NoteCut or NoteFade was written
    bool released = false;     // key-off received
    bool noteFade = false;     // NNA Fade: fades out without key-off
    bool tail = false;         // handed to a background channel
    bool vibOn = false;
    bool tremOn = false;
    bool portaActive = false;
    int channel = -1;          // pool channel
    int patternChannel = -1;
    int noteKey = 0;           // key struck (0..119)
    int playedKey = 0;         // key + keymap transpose (the S-DSP pitch key)
    int instrument = -1;
    int sample = -1;
    ir::VoicePolicy policy;
    int vol = kMaxVolume;      // 0..64
    int master = kMaxVolume;   // channel master volume at the note's start, 0..64
    int pan = kPanCentre;      // 0..255
    int freqSlide = 0;         // period units per tick
    int volSlide = 0;
    int panSlide = 0;
    int finetune = 0;          // tuning in effect, 1/128 semitone (E5x)
    int portaSpeed = 0;        // tone portamento, period units per tick
    int arpSize = 0;
    int arp[3] = {0, 0, 0};
    int volPos = -1;
    int panPos = -1;
    int pitchPos = -1;
    int fadeout = kFadeFull;
    int emittedVol = -1;
    int emittedPan = -1;
    int emittedCents = 0;
    std::size_t noteOnEvent = 0;
    double refPeriod = 0.0;    // period of the struck key with sample tuning
    double period = 0.0;
    double portaTarget = 0.0;
    // A tone portamento target has been set by a note. Until then a 3xx or 5xx
    // has nothing to slide towards.
    bool portaTargetSet = false;
    // Frames played from the sample's start, for one-shot samples, which end
    // when playback reaches their last frame.
    double position = 0.0;
    Lfo vib;
    Lfo trem;
    // Instrument (auto) vibrato. Its sweep shrinks the depth over the first
    // ticks of the note, as libxmp's insvib does.
    Lfo autoVib;
    int autoVibSweep = 0;
};

struct ChannelState {
    Cell cell{};
    RowPlan plan{};
    bool pendingNote = false;
    int instrument = -1;       // IR instrument index, -1 = none yet
    // Key of the channel's last note. A note-less instrument row picks its
    // sub-instrument by this key, as libxmp does.
    int lastKey = 60;
    int pan = kPanCentre;
    int master = kMaxVolume;   // channel master volume, from the module
    int masterMem = 0;         // IT Nxx memory
    int masterSlide = 0;       // IT Nxx per-tick slide, applied after tick 0
    int voice = -1;            // current voice, -1 = none
    bool finetuneSet = false;  // E5x since the last note start
    int finetune = 0;          // E5x finetune, 1/128 semitone
    int loopRow = 0;           // E60 row
    int loopCount = 0;         // E6x passes left
    int freqMem = 0;
    int finePortaUpMem = 0;
    int finePortaDownMem = 0;
    int tonePortaMem = 0;
    int volMem = 0;
    int fineVolMem = 0;
    int panMem = 0;
    int offsetMem = 0;
    int arpMem = 0;
    int vibMem = 0;
    int tremMem = 0;
    int multiRetrigMem = 0;
    Lfo vib;                   // channel LFO settings, copied into voices
    Lfo trem;
};

// The sample, pitch and envelope that a key plays on an instrument.
struct NoteTarget {
    int instrument = -1;
    int sample = -1;
    int playedKey = 0;
    int subFinetune = 0;       // sub-instrument's own finetune, 1/128 semitone
    // Key of the reference period: the played key with the sub-instrument's
    // own tuning, which is in c5Speed. Slides are measured from it.
    double refKey = 60.0;
    int defaultVolume = kMaxVolume;
    ir::VoicePolicy policy;
    ir::AutoVibrato autoVibrato;  // instrument vibrato (XM vib*, IT vws/vdp/vrt/vsw)
};

double periodFor(bool linear, double key) {
    if (linear) {
        return (240.0 - key) * 16.0;
    }
    return kAmigaPeriodBase * std::pow(2.0, -key / 12.0);
}

// Moves a period by `semitones` (positive = higher pitch). The sample rate
// already holds the sub-instrument's tuning, so a channel finetune change is
// a shift of the voice's period.
double shiftPeriod(bool linear, double period, double semitones) {
    if (linear) {
        return period - semitones * 16.0;
    }
    return period * std::pow(2.0, -semitones / 12.0);
}

// Cents from the reference period up to `period` (positive = higher pitch).
double centsBetween(bool linear, double refPeriod, double period) {
    if (linear) {
        return (refPeriod - period) * kLinearCentsPerUnit;
    }
    return 1200.0 * std::log2(refPeriod / period);
}

// libxmp's get_envelope: the envelope value at tick x, or `fallback` when the
// envelope is off.
int envelopeValue(const ir::Envelope& env, int x, int fallback) {
    const int count = static_cast<int>(env.points.size());
    if (x < 0 || !env.enabled || count <= 0) {
        return fallback;
    }
    int idx = count - 1;
    int x1 = env.points[idx].tick;
    if (x >= x1 || idx == 0) {
        return env.points[idx].value;
    }
    do {
        --idx;
        x1 = env.points[idx].tick;
    } while (idx > 0 && x1 > x);
    const int y1 = env.points[idx].value;
    const int x2 = env.points[idx + 1].tick;
    const int y2 = env.points[idx + 1].value;
    if (x < x1 || x2 < x1) {
        return y1;
    }
    return x2 == x1 ? y2 : ((y2 - y1) * (x - x1)) / (x2 - x1) + y1;
}

// libxmp's update_envelope_xm / update_envelope_it: advances the envelope
// position by one tick and applies its sustain and loop rules.
int advanceEnvelope(
    const ir::Envelope& env,
    int x,
    bool release,
    bool it
) {
    if (x < 0xFFFF) {
        ++x;
    }
    if (x < 0) {
        return -1;
    }
    if (!env.enabled || env.points.empty()) {
        return x;
    }
    const int last = static_cast<int>(env.points.size()) - 1;
    const auto tickAt = [&](int index) {
        return env.points[std::clamp(index, 0, last)].tick;
    };
    const bool hasLoop = env.loop;
    const bool hasSustain = env.sustain;
    if (it) {
        // The sustain loop holds while the key is down. Key-off leaves it, so
        // the envelope runs out.
        if (hasSustain && !release) {
            if (x == tickAt(env.sustainEnd) + 1) {
                x = tickAt(env.sustainStart);
            }
        } else if (hasLoop) {
            if (x > tickAt(env.loopEnd)) {
                x = tickAt(env.loopStart);
            }
        }
        return x;
    }
    if (hasSustain && x > tickAt(env.sustainStart) + 1) {
        release = true;
    }
    if (hasSustain && !release && x >= tickAt(env.sustainStart)) {
        x = tickAt(env.sustainStart);
    }
    if (hasLoop && x == tickAt(env.loopEnd)) {
        const bool escapes =
            release && hasSustain && env.sustainStart == env.loopEnd;
        if (!escapes) {
            x = tickAt(env.loopStart);
        }
    }
    return x;
}

// libxmp's check_envelope_end: the envelope has passed its last point.
bool envelopeEnded(const ir::Envelope& env, int x) {
    if (!env.enabled || env.points.empty()) {
        return false;
    }
    const int idx = static_cast<int>(env.points.size()) - 1;
    return (x >= env.points[idx].tick || idx == 0) && !env.loop;
}

// libxmp's check_envelope_fade (IT): 1 when the fade starts, -1 when the
// envelope ends at zero, 0 otherwise.
int envelopeFade(const ir::Envelope& env, int x) {
    if (!env.enabled || env.points.empty()) {
        return 0;
    }
    const ir::EnvelopePoint& last = env.points.back();
    if (x > last.tick) {
        return last.value == 0 ? -1 : 1;
    }
    return 0;
}

// libxmp's get_lfo_mod (and st3/ft2 variants). Returns the waveform value
// times the depth.
int lfoValue(const Lfo& lfo, bool st3, bool ft2) {
    if (lfo.rate == 0) {
        return 0;
    }
    int value = 0;
    switch (lfo.waveform & 3) {
        case 1:
            value = ft2
                ? (((lfo.phase + 32) & 63) << 3) - 255
                : 255 - (lfo.phase << 3);
            break;
        case 2:
            value = lfo.phase < 32 ? 255 : (st3 ? 0 : -255);
            break;
        default:
            value = kSineTable[static_cast<std::size_t>(lfo.phase)];
            break;
    }
    return value * lfo.depth;
}

void advanceLfo(Lfo& lfo) {
    lfo.phase = (lfo.phase + lfo.rate) & 63;
}

// Retrigger volume change (Qxy and the S3M/IT table).
int panTo7(int pan) {
    return static_cast<int>(std::lround(pan * 127.0 / kMaxPan));
}

int retriggerVolume(int vol, int change) {
    switch (change) {
        case 1: vol -= 1; break;
        case 2: vol -= 2; break;
        case 3: vol -= 4; break;
        case 4: vol -= 8; break;
        case 5: vol -= 16; break;
        case 6: vol = vol * 2 / 3; break;
        case 7: vol = vol / 2; break;
        case 9: vol += 1; break;
        case 0xA: vol += 2; break;
        case 0xB: vol += 4; break;
        case 0xC: vol += 8; break;
        case 0xD: vol += 16; break;
        case 0xE: vol = vol * 3 / 2; break;
        case 0xF: vol = vol * 2; break;
        default: break;
    }
    return std::clamp(vol, 0, kMaxVolume);
}

// Order of events that share a tick: releases first, then note starts, then
// controllers, so a retrigger on the same tick releases before it starts.
int eventOrder(ir::EventKind kind) {
    switch (kind) {
        case ir::EventKind::NoteOff:
        case ir::EventKind::NoteFade:
        case ir::EventKind::NoteCut:
            return 0;
        case ir::EventKind::Instrument:
        case ir::EventKind::NoteOn:
            return 1;
        default:
            return 2;
    }
}

class Unroller {
public:
    Unroller(const TrackerModule& module, const UnrollOptions& options)
        : module_(module),
          song_(module.song),
          options_(options) {
        isMod_ = module.format == ir::SourceFormat::Mod;
        isXm_ = module.format == ir::SourceFormat::Xm;
        isIt_ = module.format == ir::SourceFormat::It;
        isS3m_ = module.format == ir::SourceFormat::S3m;
        volumeSlidesEveryFrame_ = module.volumeSlidesEveryFrame;
        isSt3_ = module.format == ir::SourceFormat::S3m ||
                 module.format == ir::SourceFormat::It;
        linear_ = module.linearFrequencies;
        channelCount_ = std::max(module.channelCount, 0);
        volumeBase_ = module.volumeBase > 0 ? module.volumeBase : kMaxVolume;
        gvolBase_ = isIt_ ? 128 : kMaxVolume;
        gvol_ = gvolBase_;
        speed_ = module.initialSpeed > 0 ? module.initialSpeed : 6;
        bpm_ = song_.tempo.empty() ? kDefaultBpm : song_.tempo.front().bpm;
        channels_.resize(static_cast<std::size_t>(channelCount_));
        for (int c = 0; c < channelCount_; ++c) {
            const auto index = static_cast<std::size_t>(c);
            const bool known = index < song_.channels.size();
            channels_[index].pan = known ? song_.channels[index].initialPan : kPanCentre;
            channels_[index].master = known
                ? std::clamp(song_.channels[index].initialVolume, 0, kMaxVolume)
                : kMaxVolume;
        }
        usage_.maxKey.assign(song_.samples.size(), -1);
    }

    UnrolledTracker run();

private:
    struct RowNext {
        std::size_t order = 0;
        int row = 0;
    };

    RowNext playRow(std::size_t order, const Pattern& pattern, int row);
    void beginRow(int c);
    void noteAndEffects(int c);
    void frameEffects(int c, int frame);
    void applyEffect(int c, int code, int param);
    void applyExtended(int c, int param);
    void applyVolumeSlide(Voice* voice, int param);
    void setArpeggio(Voice& voice, int param);
    int memoryOf(int& memory, int param) const;
    void countUnsupported(int key);

    bool resolveNote(int instrument, int key, NoteTarget& out) const;
    int liveVoice(int c);
    int startNote(int c, int key, int offsetFrames);
    int startVoice(int c, int key, const NoteTarget& target, int offsetFrames);
    void retrigger(int c, int voiceIndex, int volumeChange);
    void releaseVoice(int voiceIndex);
    void cutVoice(int voiceIndex);
    void fadeVoice(int voiceIndex);
    void markTail(int voiceIndex);
    void killVoice(int voiceIndex);
    void applyDuplicateAction(int voiceIndex, ir::DuplicateAction action);
    int allocChannel();
    int aliveVoices() const;
    void emit(const Voice& voice, ir::EventKind kind);
    void emitValue(const Voice& voice, ir::EventKind kind, int value);
    void processVoices(int frame);
    void updateVoice(int voiceIndex, int frame);
    void globalFrame();
    void setBpm(double value);
    bool anyLoopCounter() const;

    const TrackerModule& module_;
    const ir::Song& song_;
    UnrollOptions options_;
    bool isMod_ = false;
    bool isXm_ = false;
    bool isIt_ = false;
    bool isSt3_ = false;
    bool isS3m_ = false;
    bool volumeSlidesEveryFrame_ = false;
    bool linear_ = false;
    int channelCount_ = 0;
    int volumeBase_ = kMaxVolume;
    int gvolBase_ = kMaxVolume;
    int speed_ = 6;
    double bpm_ = kDefaultBpm;
    int tempoSlide_ = 0;
    int tempoSlideMem_ = 0;
    int gvol_ = kMaxVolume;
    int gvolSlide_ = 0;
    int gvolMem_ = 0;
    std::int64_t tick_ = 0;
    std::vector<ChannelState> channels_;
    std::vector<Voice> voices_;
    std::vector<int> alive_;
    std::vector<int> poolOwner_;        // per pool channel: voice or -1
    std::vector<ir::Channel> pool_;
    std::vector<ir::Event> events_;
    std::vector<TempoEvent> tempo_;
    // Starts of the bars compaction may slice at, in ticks.
    std::vector<std::int64_t> barBoundaries_;
    PlayedUsage usage_;
    UnrollStats stats_;
};

UnrolledTracker Unroller::run() {
    tempo_.push_back(TempoEvent{0, bpm_});
    std::int64_t loopStart = -1;
    std::size_t order = 0;
    int row = 0;
    std::map<std::int64_t, std::int64_t> visited;

    const auto& orders = module_.orders;
    const auto& patterns = module_.patterns;
    while (true) {
        if (tick_ >= options_.maxTicks) {
            stats_.hitTickLimit = true;
            break;
        }
        while (order < orders.size() && orders[order] == kSkipOrder) {
            ++order;
            row = 0;
        }
        if (order >= orders.size()) {
            stats_.noPlayableOrder = stats_.rowsPlayed == 0;
            break;
        }
        const int pattern = orders[order];
        if (pattern < 0 || pattern >= static_cast<int>(patterns.size())) {
            stats_.noPlayableOrder = stats_.rowsPlayed == 0;
            break;   // 0xFF or an invalid entry ends the song
        }
        const Pattern& current = patterns[static_cast<std::size_t>(pattern)];
        if (row >= current.rows) {
            ++order;
            row = 0;
            continue;
        }
        // Once the flow revisits a row with no pattern loop running, the song
        // repeats from there.
        if (!anyLoopCounter()) {
            const std::int64_t key =
                static_cast<std::int64_t>(order) * kRowKeyStride + row;
            const auto [it, inserted] = visited.emplace(key, tick_);
            if (!inserted) {
                loopStart = it->second;
                stats_.loopDetected = true;
                break;
            }
        }
        const RowNext next = playRow(order, current, row);
        order = next.order;
        row = next.row;
    }

    std::stable_sort(
        events_.begin(),
        events_.end(),
        [](const ir::Event& left, const ir::Event& right) {
            if (left.tick != right.tick) {
                return left.tick < right.tick;
            }
            return eventOrder(left.kind) < eventOrder(right.kind);
        }
    );

    // The result carries the sample metadata only. Conditioning reads the PCM
    // from the module, so copying it here would duplicate megabytes for nothing.
    UnrolledTracker result;
    result.song.format = song_.format;
    result.song.title = song_.title;
    result.song.sourcePath = song_.sourcePath;
    result.song.timeSignatures = song_.timeSignatures;
    result.song.instruments = song_.instruments;
    result.song.samples.reserve(song_.samples.size());
    for (const ir::Sample& sample : song_.samples) {
        ir::Sample metadata;
        metadata.name = sample.name;
        metadata.c5Speed = sample.c5Speed;
        metadata.loop = sample.loop;
        metadata.loopStart = sample.loopStart;
        metadata.loopEnd = sample.loopEnd;
        metadata.isOneShot = sample.isOneShot;
        result.song.samples.push_back(std::move(metadata));
    }
    result.song.ticksPerQuarter = ir::kTrackerTicksPerQuarter;
    result.song.events = std::move(events_);
    result.song.channels = std::move(pool_);
    result.song.tempo = std::move(tempo_);
    result.song.durationTicks = tick_;
    result.song.loopStartTick = stats_.loopDetected ? loopStart : -1;
    result.song.barBoundaries = std::move(barBoundaries_);
    result.usage = std::move(usage_);
    result.stats = stats_;
    return result;
}

Unroller::RowNext Unroller::playRow(
    std::size_t order,
    const Pattern& pattern,
    int row
) {
    ++stats_.rowsPlayed;
    // Bars for compaction start at every 16th row of a pattern, and at its
    // first row. A pattern that repeats then cuts into the same bars.
    if (row % kBarRows == 0 &&
        (barBoundaries_.empty() || barBoundaries_.back() != tick_)) {
        barBoundaries_.push_back(tick_);
    }
    bool jump = false;
    bool brk = false;
    bool loop = false;
    std::size_t jumpOrder = 0;
    int breakRow = 0;
    int loopRow = 0;
    int delay = 0;
    tempoSlide_ = 0;
    gvolSlide_ = 0;

    // Row-level flow: speed, tempo, jumps, breaks, loops and row delay take
    // effect before the row's ticks run.
    const auto flow = [&](int c, int code, int param) {
        ChannelState& ch = channels_[static_cast<std::size_t>(c)];
        switch (code) {
            case fx::kSpeed:
                if (param > 0) {
                    if (param < 0x20) {
                        speed_ = param;
                    } else {
                        setBpm(param);
                    }
                }
                break;
            case fx::kS3mSpeed:
                if (param > 0) {
                    speed_ = param;
                }
                break;
            case fx::kS3mBpm:
                if (param > 0) {
                    setBpm(param);
                }
                break;
            case fx::kItBpm: {
                const int high = highNibble(param);
                const int low = lowNibble(param);
                if (high == 0 || high == 1) {
                    if (low != 0) {
                        tempoSlideMem_ = high == 0 ? -low : low;
                    }
                    tempoSlide_ = tempoSlideMem_;
                } else {
                    setBpm(param);
                }
                break;
            }
            case fx::kJump:
                jump = true;
                jumpOrder = static_cast<std::size_t>(param);
                break;
            case fx::kBreak:
                brk = true;
                breakRow = 10 * highNibble(param) + lowNibble(param);
                break;
            case fx::kItBreak:
                brk = true;
                breakRow = param;
                break;
            case fx::kItRowDelay:
                if (delay == 0) {
                    delay = lowNibble(param);
                }
                break;
            case fx::kExtended:
                if (highNibble(param) == fx::kExPatternLoop) {
                    if (lowNibble(param) == 0) {
                        ch.loopRow = row;
                    } else {
                        if (ch.loopCount == 0) {
                            ch.loopCount = lowNibble(param);
                        } else {
                            --ch.loopCount;
                        }
                        if (ch.loopCount > 0) {
                            loop = true;
                            loopRow = ch.loopRow;
                        }
                    }
                } else if (highNibble(param) == fx::kExPattDelay) {
                    if (delay == 0) {
                        delay = lowNibble(param);
                    }
                }
                break;
            case fx::kPattDelay:
                if (delay == 0) {
                    delay = param;
                }
                break;
            default:
                break;
        }
    };

    // Per-row plan: frames of key-off, cut, delay and retrigger, from the row's
    // effects. Memory-dependent parameters are resolved here once per row.
    const auto plan = [&](ChannelState& ch, int code, int param) {
        switch (code) {
            case fx::kKeyOff:
                ch.plan.keyOffAt = 0;
                break;
            case fx::kMultiRetrig: {
                const int p = memoryOf(ch.multiRetrigMem, param);
                if (lowNibble(p) > 0) {
                    ch.plan.retrigEvery = lowNibble(p);
                    ch.plan.retrigVolume = highNibble(p);
                }
                break;
            }
            case fx::kExtended:
                switch (highNibble(param)) {
                    case fx::kExRetrig:
                        if (lowNibble(param) > 0) {
                            ch.plan.retrigEvery = lowNibble(param);
                            ch.plan.retrigVolume = 0;
                        }
                        break;
                    case fx::kExCut:
                        ch.plan.cutAt = lowNibble(param);
                        break;
                    case fx::kExDelay:
                        if (lowNibble(param) > 0) {
                            ch.plan.delayAt = lowNibble(param);
                        }
                        break;
                    default:
                        break;
                }
                break;
            default:
                break;
        }
    };

    for (int c = 0; c < channelCount_; ++c) {
        ChannelState& ch = channels_[static_cast<std::size_t>(c)];
        const std::size_t index =
            static_cast<std::size_t>(row) * channelCount_ + c;
        ch.cell = index < pattern.cells.size() ? pattern.cells[index] : Cell{};
        ch.plan = RowPlan{};
        // Per-tick channel slides, like the voice slides, last for one row.
        ch.masterSlide = 0;
        ch.pendingNote = false;
        if (ch.cell.instrument != 0) {
            ch.instrument = ch.cell.instrument - 1;
        }
        if (ch.voice >= 0 && voices_[static_cast<std::size_t>(ch.voice)].alive) {
            // Per-tick effects (slides, arpeggio, vibrato, tremolo) last for
            // the row that sets them, so they reset here.
            Voice& current = voices_[static_cast<std::size_t>(ch.voice)];
            current.freqSlide = 0;
            current.volSlide = 0;
            current.panSlide = 0;
            current.portaActive = false;
            current.arpSize = 0;
            current.vibOn = false;
            current.tremOn = false;
        }
        flow(c, ch.cell.effect, ch.cell.effectParam);
        flow(c, ch.cell.volumeEffect, ch.cell.volumeEffectParam);
        plan(ch, ch.cell.effect, ch.cell.effectParam);
        plan(ch, ch.cell.volumeEffect, ch.cell.volumeEffectParam);
    }

    const int rowTicks = speed_ * (1 + delay);
    for (int frame = 0; frame < rowTicks; ++frame) {
        if (tick_ >= options_.maxTicks) {
            break;
        }
        for (int c = 0; c < channelCount_; ++c) {
            ChannelState& ch = channels_[static_cast<std::size_t>(c)];
            if (frame == 0) {
                beginRow(c);
            } else if (ch.pendingNote && frame == ch.plan.delayAt) {
                ch.pendingNote = false;
                noteAndEffects(c);
            }
            frameEffects(c, frame);
        }
        if (frame > 0) {
            globalFrame();
        }
        processVoices(frame);
        ++tick_;
    }

    RowNext next{order, row + 1};
    if (loop) {
        next = {order, loopRow};
    } else if (jump) {
        next = {jumpOrder, brk ? breakRow : 0};
    } else if (brk) {
        next = {order + 1, breakRow};
    }
    return next;
}

void Unroller::beginRow(int c) {
    ChannelState& ch = channels_[static_cast<std::size_t>(c)];
    const int note = ch.cell.note;
    if (note == fx::kNoteOff) {
        if (const int v = liveVoice(c); v >= 0) {
            releaseVoice(v);
        }
    } else if (note == fx::kNoteCut) {
        if (const int v = liveVoice(c); v >= 0) {
            cutVoice(v);
        }
    } else if (note == fx::kNoteFade) {
        if (const int v = liveVoice(c); v >= 0) {
            fadeVoice(v);
        }
    }
    if (isNoteKey(note) && ch.plan.delayAt > 0 && ch.plan.delayAt < speed_) {
        ch.pendingNote = true;
        return;
    }
    noteAndEffects(c);
}

void Unroller::noteAndEffects(int c) {
    ChannelState& ch = channels_[static_cast<std::size_t>(c)];
    const bool tonePorta = ch.cell.effect == fx::kTonePorta ||
                           ch.cell.volumeEffect == fx::kTonePorta;
    int offsetFrames = 0;
    if (ch.cell.effect == fx::kOffset) {
        offsetFrames = memoryOf(ch.offsetMem, ch.cell.effectParam) * 256;
    }
    if (!isNoteKey(ch.cell.note) && ch.cell.note != fx::kNoteOff &&
        ch.cell.instrument != 0) {
        // libxmp: a valid instrument number resets the channel's volume to
        // that instrument's default, with or without a note. The sample keeps
        // playing, and a slide on the row runs from the reset level, so
        // ProTracker-style repeated volume slides stay at their intended level.
        if (const int v = liveVoice(c); v >= 0) {
            NoteTarget target;
            if (resolveNote(ch.instrument, ch.lastKey, target)) {
                voices_[static_cast<std::size_t>(v)].vol =
                    target.defaultVolume;
            }
        }
    }
    if (isNoteKey(ch.cell.note)) {
        const int key = ch.cell.note - 1;
        ch.lastKey = key;
        if (tonePorta) {
            // Tone portamento moves the sounding voice to the new pitch
            // without starting a new note. An instrument number on the row
            // still resets the volume to that instrument's default, as libxmp
            // does; the sample keeps playing.
            if (const int v = liveVoice(c); v >= 0) {
                NoteTarget target;
                if (resolveNote(ch.instrument, key, target)) {
                    Voice& voice = voices_[static_cast<std::size_t>(v)];
                    const int finetune = ch.finetuneSet ? ch.finetune : target.subFinetune;
                    voice.portaTarget = shiftPeriod(
                        linear_,
                        periodFor(linear_, target.refKey),
                        (finetune - target.subFinetune) / 128.0);
                    voice.portaActive = true;
                    voice.portaTargetSet = true;
                    if (ch.cell.instrument != 0) {
                        voice.vol = target.defaultVolume;
                    }
                }
            }
        } else {
            startNote(c, key, offsetFrames);
        }
    }
    if (ch.cell.volume != 0) {
        if (const int v = liveVoice(c); v >= 0) {
            voices_[static_cast<std::size_t>(v)].vol =
                std::clamp(ch.cell.volume - 1, 0, kMaxVolume);
        }
    }
    applyEffect(c, ch.cell.effect, ch.cell.effectParam);
    applyEffect(c, ch.cell.volumeEffect, ch.cell.volumeEffectParam);
}

void Unroller::frameEffects(int c, int frame) {
    ChannelState& ch = channels_[static_cast<std::size_t>(c)];
    if (frame == ch.plan.keyOffAt) {
        if (const int v = liveVoice(c); v >= 0) {
            releaseVoice(v);
        }
    }
    if (frame == ch.plan.cutAt) {
        if (const int v = liveVoice(c); v >= 0) {
            voices_[static_cast<std::size_t>(v)].vol = 0;
        }
    }
    if (frame > 0 && ch.plan.retrigEvery > 0 &&
        frame % ch.plan.retrigEvery == 0) {
        if (const int v = liveVoice(c); v >= 0) {
            retrigger(c, v, ch.plan.retrigVolume);
        }
    }
    if (frame > 0 && ch.masterSlide != 0) {
        ch.master = std::clamp(ch.master + ch.masterSlide, 0, kMaxVolume);
        if (const int v = liveVoice(c); v >= 0) {
            voices_[static_cast<std::size_t>(v)].master = ch.master;
        }
    }
}

void Unroller::applyEffect(int c, int code, int param) {
    if (code == 0 && param == 0) {
        return;
    }
    ChannelState& ch = channels_[static_cast<std::size_t>(c)];
    const int vi = liveVoice(c);
    Voice* v = vi >= 0 ? &voices_[static_cast<std::size_t>(vi)] : nullptr;
    switch (code) {
        case fx::kArpeggio:
            if (v != nullptr && param != 0) {
                setArpeggio(*v, param);
            }
            break;
        case fx::kS3mArpeggio: {
            const int p = memoryOf(ch.arpMem, param);
            if (v != nullptr && p != 0) {
                setArpeggio(*v, p);
            }
            break;
        }
        case fx::kPortaUp:
        case fx::kPortaDown: {
            const int p = memoryOf(ch.freqMem, param);
            const double sign = code == fx::kPortaUp ? -1.0 : 1.0;
            if (v == nullptr || p == 0) {
                break;
            }
            if (!isMod_ && highNibble(p) == 0xF) {
                v->period += sign * lowNibble(p);
            } else if (!isMod_ && highNibble(p) == 0xE) {
                v->period += sign * 0.25 * lowNibble(p);
            } else {
                v->freqSlide = static_cast<int>(sign) * p;
            }
            break;
        }
        case fx::kTonePorta:
            memoryOf(ch.tonePortaMem, param);
            if (v != nullptr) {
                v->portaSpeed = ch.tonePortaMem;
                // A tone portamento slides only on the rows that carry it.
                // libxmp and ProTracker stop it on the next row without 3xx.
                v->portaActive = v->portaTargetSet;
            }
            break;
        case fx::kVibrato:
        case fx::kFineVibrato: {
            const int p = memoryOf(ch.vibMem, param);
            const int depth = code == fx::kVibrato
                ? lowNibble(p) << 2
                : lowNibble(p);
            if (depth != 0) {
                ch.vib.depth = depth;
            }
            if (highNibble(p) != 0) {
                ch.vib.rate = highNibble(p);
            }
            if (v != nullptr) {
                v->vib.depth = ch.vib.depth;
                v->vib.rate = ch.vib.rate;
                v->vib.waveform = ch.vib.waveform;
                v->vibOn = true;
            }
            break;
        }
        case fx::kToneVolSlide:
            if (v != nullptr) {
                v->portaSpeed = ch.tonePortaMem;
                v->portaActive = v->portaTargetSet;
            }
            applyVolumeSlide(v, memoryOf(ch.volMem, param));
            break;
        case fx::kVibratoVolSlide:
            if (v != nullptr) {
                v->vib.depth = ch.vib.depth;
                v->vib.rate = ch.vib.rate;
                v->vib.waveform = ch.vib.waveform;
                v->vibOn = true;
            }
            applyVolumeSlide(v, memoryOf(ch.volMem, param));
            break;
        case fx::kTremolo: {
            const int p = memoryOf(ch.tremMem, param);
            if (lowNibble(p) != 0) {
                ch.trem.depth = lowNibble(p);
            }
            if (highNibble(p) != 0) {
                ch.trem.rate = highNibble(p);
            }
            if (v != nullptr) {
                v->trem.depth = ch.trem.depth;
                v->trem.rate = ch.trem.rate;
                v->trem.waveform = ch.trem.waveform;
                v->tremOn = true;
            }
            break;
        }
        case fx::kSetPan:
            ch.pan = param;
            if (v != nullptr) {
                v->pan = param;
            }
            break;
        case fx::kOffset:
            break;   // applied with the note
        case fx::kVolSlide:
            applyVolumeSlide(v, memoryOf(ch.volMem, param));
            break;
        case fx::kVolSlide2:
            applyVolumeSlide(v, param);
            break;
        case fx::kVolSlideUp2:
            if (v != nullptr) {
                v->volSlide = param;
            }
            break;
        case fx::kVolSlideDown2:
            if (v != nullptr) {
                v->volSlide = -param;
            }
            break;
        case fx::kFineVolSlideUp:
        case fx::kFineVolSlideUp2:
            if (v != nullptr) {
                v->vol = std::clamp(v->vol + param, 0, volumeBase_);
            }
            break;
        case fx::kFineVolSlideDown:
        case fx::kFineVolSlideDown2:
            if (v != nullptr) {
                v->vol = std::clamp(v->vol - param, 0, volumeBase_);
            }
            break;
        case fx::kVolSet:
            if (v != nullptr) {
                v->vol = std::clamp(param, 0, kMaxVolume);
            }
            break;
        case fx::kExtended:
            applyExtended(c, param);
            break;
        case fx::kGlobalVol:
            gvol_ = std::clamp(param, 0, gvolBase_);
            break;
        case fx::kTrkVol:
            // IT Mxx: the channel's master volume, also for the sounding note.
            ch.master = std::clamp(param, 0, kMaxVolume);
            if (v != nullptr) {
                v->master = ch.master;
            }
            break;
        case fx::kTrkVSlide: {
            // IT Nxx: fine slides (Fx / xF) apply once on the row; the others
            // slide on every tick after the first.
            const int p = memoryOf(ch.masterMem, param);
            const int high = highNibble(p);
            const int low = lowNibble(p);
            if (high == 0xF && low != 0) {
                ch.master = std::clamp(ch.master - low, 0, kMaxVolume);
                ch.masterSlide = 0;
            } else if (low == 0xF && high != 0) {
                ch.master = std::clamp(ch.master + high, 0, kMaxVolume);
                ch.masterSlide = 0;
            } else {
                ch.masterSlide = high != 0 ? high : -low;
            }
            if (v != nullptr) {
                v->master = ch.master;
            }
            break;
        }
        case fx::kGlobalVolSlide: {
            const int p = memoryOf(gvolMem_, param);
            gvolSlide_ = highNibble(p) != 0 ? highNibble(p) : -lowNibble(p);
            break;
        }
        case fx::kPanSlide:
        case fx::kItPanSlide: {
            const int p = memoryOf(ch.panMem, param);
            if (v != nullptr) {
                v->panSlide = lowNibble(p) - highNibble(p);
            }
            break;
        }
        case fx::kPanSlideNoMemory:
            if (v != nullptr) {
                v->panSlide = lowNibble(param) - highNibble(param);
            }
            break;
        case fx::kFinePortaUp:
            if (v != nullptr) {
                v->period -= param;
            }
            break;
        case fx::kFinePortaDown:
            if (v != nullptr) {
                v->period += param;
            }
            break;
        // Row-level effects, handled before the row's ticks.
        case fx::kKeyOff:
        case fx::kMultiRetrig:
        case fx::kSpeed:
        case fx::kS3mSpeed:
        case fx::kS3mBpm:
        case fx::kItBpm:
        case fx::kJump:
        case fx::kBreak:
        case fx::kItBreak:
        case fx::kItRowDelay:
        case fx::kPattDelay:
            break;
        default:
            countUnsupported(code);
            break;
    }
}

void Unroller::applyExtended(int c, int param) {
    ChannelState& ch = channels_[static_cast<std::size_t>(c)];
    const int vi = liveVoice(c);
    Voice* v = vi >= 0 ? &voices_[static_cast<std::size_t>(vi)] : nullptr;
    const int x = lowNibble(param);
    switch (highNibble(param)) {
        case fx::kExFinePortaUp:
            if (v != nullptr) {
                v->period -= memoryOf(ch.finePortaUpMem, x);
            } else {
                memoryOf(ch.finePortaUpMem, x);
            }
            break;
        case fx::kExFinePortaDown:
            if (v != nullptr) {
                v->period += memoryOf(ch.finePortaDownMem, x);
            } else {
                memoryOf(ch.finePortaDownMem, x);
            }
            break;
        case fx::kExVibratoWave:
            ch.vib.waveform = x & 3;
            if (v != nullptr) {
                v->vib.waveform = ch.vib.waveform;
            }
            break;
        case fx::kExTremoloWave:
            ch.trem.waveform = x & 3;
            if (v != nullptr) {
                v->trem.waveform = ch.trem.waveform;
            }
            break;
        case fx::kExSetPan:
            ch.pan = x * 16;
            if (v != nullptr) {
                v->pan = ch.pan;
            }
            break;
        case fx::kExFineVolUp:
            if (v != nullptr) {
                v->vol = std::clamp(
                    v->vol + memoryOf(ch.fineVolMem, x), 0, volumeBase_);
            } else {
                memoryOf(ch.fineVolMem, x);
            }
            break;
        case fx::kExFineVolDown:
            if (v != nullptr) {
                v->vol = std::clamp(
                    v->vol - memoryOf(ch.fineVolMem, x), 0, volumeBase_);
            } else {
                memoryOf(ch.fineVolMem, x);
            }
            break;
        case fx::kExSetFinetune: {
            // libxmp reads the nibble as a signed value in 1/128 semitone
            // steps (-128..+112), the same reading as the MOD finetune.
            const int finetune = static_cast<std::int8_t>(x << 4);
            ch.finetuneSet = true;
            ch.finetune = finetune;
            if (v != nullptr) {
                const double change = (finetune - v->finetune) / 128.0;
                v->period = shiftPeriod(linear_, v->period, change);
                if (v->portaActive) {
                    v->portaTarget = shiftPeriod(linear_, v->portaTarget, change);
                }
                v->finetune = finetune;
            }
            break;
        }
        case fx::kExRetrig:
        case fx::kExCut:
        case fx::kExDelay:
        case fx::kExPattDelay:
        case fx::kExPatternLoop:
            break;
        default:
            countUnsupported(0x100 + highNibble(param));
            break;
    }
}

void Unroller::applyVolumeSlide(Voice* voice, int param) {
    if (voice == nullptr || param == 0) {
        return;
    }
    const int high = highNibble(param);
    const int low = lowNibble(param);
    if (!isMod_ && low == 0xF && high != 0) {
        voice->vol = std::clamp(voice->vol + high, 0, volumeBase_);
    } else if (!isMod_ && high == 0xF && low != 0) {
        voice->vol = std::clamp(voice->vol - low, 0, volumeBase_);
    } else if (isS3m_) {
        // Scream Tracker 3 (libxmp QUIRK_VOLPDN): a down nibble wins when both
        // are set.
        voice->volSlide = low != 0 ? -low : high;
    } else {
        voice->volSlide = high != 0 ? high : -low;
    }
}

void Unroller::setArpeggio(Voice& voice, int param) {
    voice.arpSize = 3;
    voice.arp[0] = 0;
    voice.arp[1] = highNibble(param);
    voice.arp[2] = lowNibble(param);
}

int Unroller::memoryOf(int& memory, int param) const {
    if (param != 0) {
        memory = param;
    }
    return memory;
}

void Unroller::countUnsupported(int key) {
    ++stats_.unsupportedEffects[key];
}

bool Unroller::resolveNote(int instrument, int key, NoteTarget& out) const {
    if (instrument < 0 ||
        instrument >= static_cast<int>(song_.instruments.size())) {
        return false;
    }
    const ir::Instrument& inst = song_.instruments[static_cast<std::size_t>(instrument)];
    if (key < 0 || key >= static_cast<int>(inst.keymap.size())) {
        return false;
    }
    const ir::KeyMapEntry& entry = inst.keymap[static_cast<std::size_t>(key)];
    if (entry.subInstrument >= inst.subs.size()) {
        return false;
    }
    const ir::SubInstrument& sub = inst.subs[entry.subInstrument];
    if (sub.sampleIndex < 0 ||
        sub.sampleIndex >= static_cast<int>(song_.samples.size())) {
        return false;
    }
    out.instrument = instrument;
    out.sample = sub.sampleIndex;
    out.playedKey = key + entry.transpose;
    out.refKey = out.playedKey + sub.transpose + sub.finetune / 128.0;
    out.subFinetune = sub.finetune;
    out.defaultVolume = std::clamp(sub.defaultVolume, 0, kMaxVolume);
    out.policy = sub.voice;
    out.autoVibrato = sub.vibrato;
    return true;
}

int Unroller::liveVoice(int c) {
    ChannelState& ch = channels_[static_cast<std::size_t>(c)];
    if (ch.voice >= 0 && voices_[static_cast<std::size_t>(ch.voice)].alive) {
        return ch.voice;
    }
    ch.voice = -1;
    return -1;
}

int Unroller::startNote(int c, int key, int offsetFrames) {
    ChannelState& ch = channels_[static_cast<std::size_t>(c)];
    NoteTarget target;
    if (!resolveNote(ch.instrument, key, target)) {
        return -1;
    }
    // A new note takes the sample's tuning; E5x on the same row sets it after.
    ch.finetuneSet = false;
    // Duplicate check first: other voices that match the new note's
    // instrument policy are cut, released or faded.
    if (target.policy.duplicateCheck != ir::DuplicateCheck::Off) {
        for (const int i : alive_) {
            const Voice& other = voices_[static_cast<std::size_t>(i)];
            if (!other.alive) {
                continue;
            }
            bool match = false;
            switch (target.policy.duplicateCheck) {
                case ir::DuplicateCheck::Note:
                    match = other.noteKey == key;
                    break;
                case ir::DuplicateCheck::Sample:
                    match = other.sample == target.sample;
                    break;
                case ir::DuplicateCheck::Instrument:
                    match = other.instrument == target.instrument;
                    break;
                case ir::DuplicateCheck::Off:
                    break;
            }
            if (match) {
                applyDuplicateAction(i, target.policy.duplicateAction);
            }
        }
    }
    // New note action: the note this channel was playing follows its own
    // instrument's NNA.
    if (const int old = liveVoice(c); old >= 0) {
        switch (voices_[static_cast<std::size_t>(old)].policy.newNoteAction) {
            case ir::NewNoteAction::Cut:
                cutVoice(old);
                break;
            case ir::NewNoteAction::Continue:
                markTail(old);
                break;
            case ir::NewNoteAction::Off:
                releaseVoice(old);
                break;
            case ir::NewNoteAction::Fade:
                fadeVoice(old);
                break;
        }
    }
    ch.voice = -1;
    return startVoice(c, key, target, offsetFrames);
}

int Unroller::startVoice(
    int c,
    int key,
    const NoteTarget& target,
    int offsetFrames
) {
    ChannelState& ch = channels_[static_cast<std::size_t>(c)];
    Voice voice;
    voice.patternChannel = c;
    voice.noteKey = key;
    voice.playedKey = target.playedKey;
    voice.instrument = target.instrument;
    voice.sample = target.sample;
    voice.policy = target.policy;
    voice.vol = target.defaultVolume;
    voice.pan = ch.pan;
    voice.master = ch.master;
    voice.refPeriod = periodFor(linear_, target.refKey);
    voice.period = voice.refPeriod;
    voice.finetune = target.subFinetune;
    voice.vib = ch.vib;
    voice.vib.phase = 0;
    voice.trem = ch.trem;
    voice.trem.phase = 0;
    // libxmp reads the rate as (vra + 2) >> 2 and starts the sweep at vsw.
    voice.autoVib.waveform = target.autoVibrato.waveform;
    voice.autoVib.depth = target.autoVibrato.depth;
    voice.autoVib.rate = (target.autoVibrato.rate + 2) >> 2;
    voice.autoVibSweep = target.autoVibrato.sweep;
    voice.channel = allocChannel();

    ir::Event event;
    event.tick = tick_;
    event.channel = static_cast<std::uint16_t>(voice.channel);
    event.kind = ir::EventKind::NoteOn;
    event.key = static_cast<std::uint8_t>(key);
    event.instrument = static_cast<std::int16_t>(target.instrument);
    event.flags = options_.echoSendChannels.count(c) != 0 ? ir::kEventEchoSend : 0;
    event.patternChannel = static_cast<std::int16_t>(c);
    event.sampleOffsetFrames = static_cast<std::uint32_t>(offsetFrames);
    // The note starts at the channel's pan, so its levels need no pan event.
    voice.emittedPan = panTo7(voice.pan);
    event.value = voice.emittedPan;
    events_.push_back(event);
    voice.noteOnEvent = events_.size() - 1;
    voice.position = offsetFrames;

    const int index = static_cast<int>(voices_.size());
    voices_.push_back(voice);
    poolOwner_[static_cast<std::size_t>(voice.channel)] = index;
    alive_.push_back(index);
    ch.voice = index;
    ++stats_.noteStarts;

    if (target.sample >= 0) {
        int& maxKey = usage_.maxKey[static_cast<std::size_t>(target.sample)];
        maxKey = std::max(maxKey, target.playedKey);
        if (offsetFrames > 0) {
            usage_.offsets.insert({target.sample, offsetFrames >> 8});
        }
    }
    return index;
}

void Unroller::retrigger(int c, int voiceIndex, int volumeChange) {
    // Copy the voice's state, cut it, and start the copy on a fresh event.
    Voice copy = voices_[static_cast<std::size_t>(voiceIndex)];
    cutVoice(voiceIndex);
    copy.alive = true;
    copy.endEmitted = false;
    copy.released = false;
    copy.noteFade = false;
    copy.tail = false;
    copy.fadeout = kFadeFull;
    copy.volPos = -1;
    copy.panPos = -1;
    copy.pitchPos = -1;
    copy.emittedVol = -1;
    copy.emittedPan = -1;
    copy.emittedCents = 0;
    copy.vib.phase = 0;
    copy.trem.phase = 0;
    copy.position = 0.0;
    copy.vol = retriggerVolume(copy.vol, volumeChange);
    copy.channel = allocChannel();

    ir::Event event;
    event.tick = tick_;
    event.channel = static_cast<std::uint16_t>(copy.channel);
    event.kind = ir::EventKind::NoteOn;
    event.key = static_cast<std::uint8_t>(copy.noteKey);
    event.instrument = static_cast<std::int16_t>(copy.instrument);
    event.flags = options_.echoSendChannels.count(copy.patternChannel) != 0
        ? ir::kEventEchoSend
        : 0;
    event.patternChannel = static_cast<std::int16_t>(copy.patternChannel);
    copy.emittedPan = panTo7(copy.pan);
    event.value = copy.emittedPan;
    events_.push_back(event);
    copy.noteOnEvent = events_.size() - 1;

    const int index = static_cast<int>(voices_.size());
    voices_.push_back(copy);
    poolOwner_[static_cast<std::size_t>(copy.channel)] = index;
    alive_.push_back(index);
    channels_[static_cast<std::size_t>(c)].voice = index;
    ++stats_.noteStarts;
}

void Unroller::releaseVoice(int voiceIndex) {
    Voice& voice = voices_[static_cast<std::size_t>(voiceIndex)];
    if (!voice.alive || voice.released) {
        return;
    }
    voice.released = true;
    if (!voice.endEmitted) {
        emit(voice, ir::EventKind::NoteOff);
        voice.endEmitted = true;
    }
    // Without a volume envelope, or with a zero fadeout, the voice has no
    // release to play: XM silences it at once, and the others end here and
    // leave the release to the S-DSP's ADSR.
    const ir::Instrument& inst = song_.instruments[static_cast<std::size_t>(voice.instrument)];
    if (!inst.volumeEnvelope.enabled && (isXm_ || inst.fadeout == 0)) {
        killVoice(voiceIndex);
    }
}

void Unroller::cutVoice(int voiceIndex) {
    Voice& voice = voices_[static_cast<std::size_t>(voiceIndex)];
    if (!voice.alive) {
        return;
    }
    if (!voice.endEmitted) {
        emit(voice, ir::EventKind::NoteCut);
        voice.endEmitted = true;
    }
    killVoice(voiceIndex);
}

void Unroller::fadeVoice(int voiceIndex) {
    Voice& voice = voices_[static_cast<std::size_t>(voiceIndex)];
    if (!voice.alive) {
        return;
    }
    if (!voice.endEmitted) {
        emit(voice, ir::EventKind::NoteFade);
        voice.endEmitted = true;
    }
    voice.noteFade = true;
    if (song_.instruments[static_cast<std::size_t>(voice.instrument)].fadeout == 0) {
        killVoice(voiceIndex);
    }
}

void Unroller::markTail(int voiceIndex) {
    Voice& voice = voices_[static_cast<std::size_t>(voiceIndex)];
    if (!voice.alive || voice.tail) {
        return;
    }
    voice.tail = true;
    ++stats_.noteTails;
    events_[voice.noteOnEvent].flags |= ir::kEventNnaTail;
    pool_[static_cast<std::size_t>(voice.channel)].nnaTail = true;
    // The tail keeps its envelopes, fadeout and pitch offset, but no longer
    // takes the channel's row effects.
    voice.freqSlide = 0;
    voice.volSlide = 0;
    voice.panSlide = 0;
    voice.portaActive = false;
    voice.arpSize = 0;
    voice.vibOn = false;
    voice.tremOn = false;
    ChannelState& ch = channels_[static_cast<std::size_t>(voice.patternChannel)];
    if (ch.voice == voiceIndex) {
        ch.voice = -1;
    }
}

void Unroller::killVoice(int voiceIndex) {
    Voice& voice = voices_[static_cast<std::size_t>(voiceIndex)];
    if (!voice.alive) {
        return;
    }
    voice.alive = false;
    if (poolOwner_[static_cast<std::size_t>(voice.channel)] == voiceIndex) {
        poolOwner_[static_cast<std::size_t>(voice.channel)] = -1;
    }
    ChannelState& ch = channels_[static_cast<std::size_t>(voice.patternChannel)];
    if (ch.voice == voiceIndex) {
        ch.voice = -1;
    }
}

void Unroller::applyDuplicateAction(int voiceIndex, ir::DuplicateAction action) {
    switch (action) {
        case ir::DuplicateAction::Cut:
            cutVoice(voiceIndex);
            break;
        case ir::DuplicateAction::Off:
            releaseVoice(voiceIndex);
            break;
        case ir::DuplicateAction::Fade:
            fadeVoice(voiceIndex);
            break;
    }
}

int Unroller::allocChannel() {
    // Like IT's virtual channel limit: at the cap, the oldest background tail
    // is cut to make room, and failing that the oldest voice.
    if (aliveVoices() >= kMaxAliveVoices) {
        int victim = -1;
        for (const int i : alive_) {
            const Voice& candidate = voices_[static_cast<std::size_t>(i)];
            if (candidate.alive && candidate.tail) {
                victim = i;
                break;
            }
        }
        if (victim < 0) {
            for (const int i : alive_) {
                if (voices_[static_cast<std::size_t>(i)].alive) {
                    victim = i;
                    break;
                }
            }
        }
        if (victim >= 0) {
            cutVoice(victim);
        }
    }
    for (std::size_t i = 0; i < poolOwner_.size(); ++i) {
        if (poolOwner_[i] < 0) {
            return static_cast<int>(i);
        }
    }
    ir::Channel channel;
    channel.name = "Voice " + std::to_string(pool_.size() + 1);
    channel.initialPan = kPanCentre;
    channel.initialVolume = kMaxVolume;
    pool_.push_back(channel);
    poolOwner_.push_back(-1);
    return static_cast<int>(pool_.size() - 1);
}

int Unroller::aliveVoices() const {
    return static_cast<int>(std::count_if(
        alive_.begin(),
        alive_.end(),
        [this](int index) {
            return voices_[static_cast<std::size_t>(index)].alive;
        }
    ));
}

void Unroller::emit(const Voice& voice, ir::EventKind kind) {
    emitValue(voice, kind, 0);
}

void Unroller::emitValue(const Voice& voice, ir::EventKind kind, int value) {
    ir::Event event;
    event.tick = tick_;
    event.channel = static_cast<std::uint16_t>(voice.channel);
    event.kind = kind;
    event.key = static_cast<std::uint8_t>(voice.noteKey);
    event.value = value;
    events_.push_back(event);
}

void Unroller::processVoices(int frame) {
    for (const int index : alive_) {
        if (voices_[static_cast<std::size_t>(index)].alive) {
            updateVoice(index, frame);
        }
    }
    alive_.erase(
        std::remove_if(
            alive_.begin(),
            alive_.end(),
            [this](int index) {
                return !voices_[static_cast<std::size_t>(index)].alive;
            }
        ),
        alive_.end()
    );
}

void Unroller::updateVoice(int voiceIndex, int frame) {
    Voice& voice = voices_[static_cast<std::size_t>(voiceIndex)];
    const ir::Instrument& inst = song_.instruments[static_cast<std::size_t>(voice.instrument)];

    // Volume slides skip the row's first frame, except for modules that set
    // the ST3 "volume slides on all frames" flag (libxmp QUIRK_VSALL).
    if (voice.volSlide != 0 && (frame > 0 || volumeSlidesEveryFrame_)) {
        voice.vol = std::clamp(voice.vol + voice.volSlide, 0, volumeBase_);
    }
    if (frame > 0) {
        if (voice.freqSlide != 0) {
            voice.period += voice.freqSlide;
        }
        if (voice.portaActive) {
            if (voice.period < voice.portaTarget) {
                voice.period = std::min(voice.period + voice.portaSpeed, voice.portaTarget);
            } else if (voice.period > voice.portaTarget) {
                voice.period = std::max(voice.period - voice.portaSpeed, voice.portaTarget);
            }
            if (voice.period == voice.portaTarget) {
                voice.portaActive = false;
            }
        }
        if (voice.panSlide != 0) {
            voice.pan = std::clamp(voice.pan + voice.panSlide, 0, kMaxPan);
        }
    }
    const bool belowRange = !linear_ && voice.period < kSilentAmigaPeriod;
    if (!linear_ && voice.period < kMinAmigaPeriod) {
        voice.period = kMinAmigaPeriod;
    }
    if (linear_) {
        voice.period = std::clamp(voice.period, kMinLinearPeriod, kMaxLinearPeriod);
    }

    // Envelopes advance every tick. Key-off sets the release on all three.
    const bool released = voice.released;
    voice.volPos = advanceEnvelope(inst.volumeEnvelope, voice.volPos, released, isIt_);
    voice.panPos = advanceEnvelope(inst.panningEnvelope, voice.panPos, released, isIt_);
    voice.pitchPos = advanceEnvelope(inst.pitchEnvelope, voice.pitchPos, released, isIt_);

    // A one-shot sample ends when playback reaches its last frame. The tick
    // advances by the rate of the pitch the voice had at the last tick.
    const ir::Sample& sample = song_.samples[static_cast<std::size_t>(voice.sample)];
    bool dead = false;
    if (sample.loop == ir::LoopMode::None) {
        const double semitones =
            (voice.playedKey - 60) / 12.0 + voice.emittedCents / 1200.0;
        voice.position += sample.c5Speed * std::exp2(semitones) * (2.5 / bpm_);
        dead = voice.position >= static_cast<double>(sample.pcm.size());
    }

    // Fadeout: after key-off it runs when the volume envelope is off or
    // loops. IT also fades at the end of its envelope and on NNA Fade.
    const int volEnv = envelopeValue(inst.volumeEnvelope, voice.volPos, kFullEnvelope);
    bool fading = voice.noteFade;
    if (released && (!inst.volumeEnvelope.enabled || inst.volumeEnvelope.loop)) {
        fading = true;
    }
    if (envelopeEnded(inst.volumeEnvelope, voice.volPos) && volEnv == 0) {
        dead = true;
    }
    if (isIt_) {
        const int state = envelopeFade(inst.volumeEnvelope, voice.volPos);
        if (state < 0) {
            dead = true;
        } else if (state > 0) {
            fading = true;
        }
    }
    if (fading) {
        if (inst.fadeout <= 0) {
            dead = true;
        } else if (voice.fadeout > inst.fadeout) {
            voice.fadeout -= inst.fadeout;
        } else {
            voice.fadeout = 0;
            dead = true;
        }
    }
    if (dead) {
        // Marks where the voice's sound stops. After a NoteOff or NoteFade the
        // lowering has already closed the note, so this only ends the voice.
        emit(voice, ir::EventKind::NoteCut);
        killVoice(voiceIndex);
        return;
    }

    int tremDelta = 0;
    if (voice.tremOn) {
        tremDelta = lfoValue(voice.trem, isSt3_, false) / 64;
        advanceLfo(voice.trem);
    }
    double vibDelta = 0.0;
    if (voice.vibOn) {
        vibDelta = lfoValue(voice.vib, isSt3_, isXm_) / 512;
        advanceLfo(voice.vib);
    }
    // libxmp's insvib: sine times depth, divided by 4096 * (1 + sweep); the
    // sweep then drops by 2 per tick until it is spent.
    if (voice.autoVib.rate != 0 && voice.autoVib.depth != 0) {
        vibDelta += lfoValue(voice.autoVib, isSt3_, isXm_) /
                    (4096.0 * (1 + voice.autoVibSweep));
        advanceLfo(voice.autoVib);
    }
    if (voice.autoVibSweep > 1) {
        voice.autoVibSweep -= 2;
    } else {
        voice.autoVibSweep = 0;
    }

    const int volEff = std::clamp(voice.vol + tremDelta, 0, volumeBase_);
    double gain = (volEnv / 64.0) *
                  (static_cast<double>(volEff) / volumeBase_) *
                  (voice.fadeout / static_cast<double>(kFadeFull)) *
                  (static_cast<double>(gvol_) / gvolBase_);
    if (isIt_) {
        gain *= inst.globalVolume / 64.0;
    }
    gain *= voice.master / 64.0;
    if (belowRange) {
        gain = 0.0;
    }
    const int vol7 = std::clamp(static_cast<int>(std::lround(gain * 127.0)), 0, 127);

    const int panEnv = envelopeValue(inst.panningEnvelope, voice.panPos, kEnvelopeCenter);
    const int finalPan = std::clamp(
        voice.pan + (panEnv - kEnvelopeCenter) * (kPanCentre - std::abs(voice.pan - kPanCentre)) / kEnvelopeCenter,
        0,
        kMaxPan
    );
    const int pan7 = static_cast<int>(
        std::lround(finalPan * 127.0 / kMaxPan)
    );

    const int pitchEnv = envelopeValue(inst.pitchEnvelope, voice.pitchPos, 0);
    const double period = voice.period + vibDelta;
    double cents = centsBetween(linear_, voice.refPeriod, period) + pitchEnv;
    if (voice.arpSize > 0) {
        cents += 100.0 * voice.arp[frame % voice.arpSize];
    }
    const int cents7 = static_cast<int>(std::lround(cents));

    if (voice.emittedVol < 0) {
        events_[voice.noteOnEvent].velocity = static_cast<std::uint8_t>(vol7);
    } else if (vol7 != voice.emittedVol) {
        emitValue(voice, ir::EventKind::Volume, vol7);
    }
    voice.emittedVol = vol7;

    if (voice.emittedPan < 0) {
        if (pan7 != 64) {
            emitValue(voice, ir::EventKind::Pan, pan7);
        }
    } else if (pan7 != voice.emittedPan) {
        emitValue(voice, ir::EventKind::Pan, pan7);
    }
    voice.emittedPan = pan7;

    // While silenced by a period below range, the pitch stays where it was.
    if (!belowRange && cents7 != voice.emittedCents) {
        emitValue(voice, ir::EventKind::Pitch, cents7);
        voice.emittedCents = cents7;
    }
    if (!belowRange) {
        stats_.maxPitchCents = std::max(
            stats_.maxPitchCents,
            static_cast<double>(std::abs(cents7))
        );
    }
    if (!belowRange && cents7 > 0 && voice.sample >= 0) {
        // The peak key this voice reaches, rounded up to a whole key. The
        // S-DSP cannot sound above its 0x3FFF pitch (4x the stored rate), so
        // a larger peak only forces the sample to be stored lower.
        const int semitones = std::min((cents7 + 99) / 100, kMaxPlayableSemitones);
        const int peak = voice.playedKey + semitones;
        int& maxKey = usage_.maxKey[static_cast<std::size_t>(voice.sample)];
        maxKey = std::max(maxKey, peak);
    }
}

void Unroller::globalFrame() {
    if (tempoSlide_ != 0) {
        setBpm(bpm_ + tempoSlide_);
    }
    if (gvolSlide_ != 0) {
        gvol_ = std::clamp(gvol_ + gvolSlide_, 0, gvolBase_);
    }
}

void Unroller::setBpm(double value) {
    const double clamped = std::clamp(value, kMinBpm, kMaxBpm);
    if (clamped == bpm_) {
        return;
    }
    bpm_ = clamped;
    if (!tempo_.empty() && tempo_.back().tick == tick_) {
        tempo_.back().bpm = bpm_;
    } else {
        tempo_.push_back(TempoEvent{tick_, bpm_});
    }
}

bool Unroller::anyLoopCounter() const {
    return std::any_of(
        channels_.begin(),
        channels_.end(),
        [](const ChannelState& ch) { return ch.loopCount > 0; }
    );
}

} // namespace

UnrolledTracker unrollTracker(
    const TrackerModule& module,
    const UnrollOptions& options
) {
    Unroller unroller(module, options);
    return unroller.run();
}

} // namespace midi2spc::tracker
