#include "midi2spc/TrackerLoader.h"

#include "xmp.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <fstream>
#include <iterator>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace midi2spc::tracker {
namespace {

// Owns a libxmp context. The context is freed when the scope ends.
class XmpContext {
public:
    XmpContext() : context_(xmp_create_context()) {
        if (context_ == nullptr) {
            throw std::runtime_error("libxmp could not create a context");
        }
    }
    ~XmpContext() { xmp_free_context(context_); }
    XmpContext(const XmpContext&) = delete;
    XmpContext& operator=(const XmpContext&) = delete;

    [[nodiscard]] xmp_context get() const noexcept { return context_; }

private:
    xmp_context context_;
};

// Releases a loaded module when the scope ends. Declared after XmpContext, so
// it is released before the context is freed.
class LoadedModule {
public:
    explicit LoadedModule(xmp_context context) : context_(context) {}
    ~LoadedModule() { xmp_release_module(context_); }
    LoadedModule(const LoadedModule&) = delete;
    LoadedModule& operator=(const LoadedModule&) = delete;

private:
    xmp_context context_;
};

// Basic bounds checks on the module data before it is copied. They reject
// flags and loop points outside the format and track or sub-instrument
// indices outside the module, so the copy below never reads past a buffer.
// Returns a description of the first problem, or an empty string.
std::string boundsProblem(const xmp_module& module) {
    constexpr int knownSampleFlags = XMP_SAMPLE_16BIT | XMP_SAMPLE_LOOP |
                                     XMP_SAMPLE_LOOP_BIDIR |
                                     XMP_SAMPLE_LOOP_REVERSE |
                                     XMP_SAMPLE_LOOP_FULL |
                                     XMP_SAMPLE_SLOOP | XMP_SAMPLE_SLOOP_BIDIR;
    for (int index = 0; index < module.smp; ++index) {
        const xmp_sample& sample = module.xxs[index];
        const std::string where = "sample " + std::to_string(index + 1);
        if ((sample.flg & ~knownSampleFlags) != 0) {
            return where + " has flags this loader does not support";
        }
        if (sample.len < 0) {
            return where + " has a negative length";
        }
        if ((sample.flg & XMP_SAMPLE_LOOP) != 0 &&
            (sample.lps < 0 || sample.lpe > sample.len ||
             sample.lps > sample.lpe)) {
            return where + " has loop points outside the sample";
        }
    }
    for (int pattern = 0; pattern < module.pat; ++pattern) {
        for (int channel = 0; channel < module.chn; ++channel) {
            const int track = module.xxp[pattern]->index[channel];
            if (track < 0 || track >= module.trk) {
                return "pattern " + std::to_string(pattern) +
                       " uses a missing track";
            }
        }
    }
    return {};
}


// libxmp's type string is "<writing tracker> <format>": "... S3M", "... XM
// 1.04", "... IT 2.14". MOD types are "<tracker> (<magic>)". The writing
// tracker's name varies (Schism, OpenMPT, ...), so the suffix decides.
ir::SourceFormat formatFromTypeName(const std::string& type, const std::string& path) {
    const auto endsWith = [&](std::string_view suffix) {
        return type.size() >= suffix.size() &&
               type.compare(type.size() - suffix.size(), suffix.size(),
                            suffix) == 0;
    };
    const auto contains = [&](std::string_view text) {
        return type.find(text) != std::string::npos;
    };
    if (endsWith(" S3M")) {
        return ir::SourceFormat::S3m;
    }
    if (contains(" XM ")) {
        return ir::SourceFormat::Xm;
    }
    if (contains(" IT ")) {
        return ir::SourceFormat::It;
    }
    if ((contains("Protracker") && !contains("Protracker 3")) ||
        contains("Noisetracker") || contains("Soundtracker") ||
        contains("Startrekker")) {
        return ir::SourceFormat::Mod;
    }
    throw std::runtime_error(
        "Unsupported tracker format for " + path + ": " + type
    );
}

// libxmp does not expose its linear-frequency quirk. The flag is read from
// the file header instead. XM stores it at byte 74 (bit 0) and IT at byte 44
// (bit 3). Both fields are little-endian, so their low byte holds the flag.
// MOD and S3M always use Amiga periods here.
bool linearFrequencyFlag(const std::string& path, ir::SourceFormat format) {
    std::size_t offset = 0;
    unsigned char mask = 0;
    if (format == ir::SourceFormat::Xm) {
        offset = 74;
        mask = 0x01;
    } else if (format == ir::SourceFormat::It) {
        offset = 44;
        mask = 0x08;
    } else {
        return false;
    }
    std::ifstream in(path, std::ios::binary);
    in.seekg(static_cast<std::streamoff>(offset));
    char byte = 0;
    in.read(&byte, 1);
    if (!in) {
        throw std::runtime_error("Tracker header truncated: " + path);
    }
    return (static_cast<unsigned char>(byte) & mask) != 0;
}

// S3M header flags (16-bit little-endian at offset 38): 0x40 is the ST3 volume
// flag, which makes volume slides run on every frame.
bool s3mVolumeSlidesEveryFrame(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    in.seekg(38);
    // Flags (0x26) and the tracker version (0x28). libxmp slides volume on
    // every frame for the ST3 volume flag and for ST3.00 files (0x1300).
    unsigned char bytes[4] = {0, 0, 0, 0};
    in.read(reinterpret_cast<char*>(bytes), 4);
    if (!in) {
        throw std::runtime_error("Tracker header truncated: " + path);
    }
    const unsigned flags = bytes[0] | (bytes[1] << 8);
    const unsigned version = bytes[2] | (bytes[3] << 8);
    return (flags & 0x40) != 0 || version == 0x1300;
}

std::string fixedString(const char* text, std::size_t size) {
    return std::string(text, ::strnlen(text, size));
}

// libxmp's c2spd convention: 8363 Hz at zero transpose and finetune, with
// 128 finetune steps per semitone. MOD samples use their own base rate, see
// kModBaseRate.
double sampleRateFor(double baseRate, int transpose, int finetune) {
    return baseRate * std::exp2((transpose * 128.0 + finetune) / 1536.0);
}

// libxmp's C-4 rate for MOD samples, which have no c2spd. Every MOD type this
// loader accepts (ProTracker, NoiseTracker, SoundTracker, StarTrekker) plays on
// the PAL Amiga clock, so C-4 is 8287 Hz (libxmp's C4_PAL_RATE). At NTSC's 8363
// a sample would sound 16 cents sharp. FastTracker-style modules use NTSC, but
// the loader rejects them as unsupported.
constexpr double kModBaseRate = 8287.0;


ir::Envelope convertEnvelope(const xmp_envelope& envelope) {
    ir::Envelope out;
    out.enabled = (envelope.flg & XMP_ENVELOPE_ON) != 0;
    out.sustain = (envelope.flg & XMP_ENVELOPE_SUS) != 0;
    out.sustainLoop = (envelope.flg & XMP_ENVELOPE_SLOOP) != 0;
    out.loop = (envelope.flg & XMP_ENVELOPE_LOOP) != 0;
    out.carry = (envelope.flg & XMP_ENVELOPE_CARRY) != 0;
    out.sustainStart = envelope.sus;
    out.sustainEnd = envelope.sue;
    out.loopStart = envelope.lps;
    out.loopEnd = envelope.lpe;
    const int count = std::clamp(envelope.npt, 0, XMP_MAX_ENV_POINTS);
    out.points.reserve(static_cast<std::size_t>(count));
    for (int point = 0; point < count; ++point) {
        out.points.push_back({
            envelope.data[point * 2],
            envelope.data[point * 2 + 1]
        });
    }
    return out;
}

ir::NewNoteAction toNewNoteAction(int value) {
    switch (value) {
        case XMP_INST_NNA_CONT: return ir::NewNoteAction::Continue;
        case XMP_INST_NNA_OFF: return ir::NewNoteAction::Off;
        case XMP_INST_NNA_FADE: return ir::NewNoteAction::Fade;
        default: return ir::NewNoteAction::Cut;
    }
}

ir::DuplicateCheck toDuplicateCheck(int value) {
    switch (value) {
        case XMP_INST_DCT_NOTE: return ir::DuplicateCheck::Note;
        case XMP_INST_DCT_SMP: return ir::DuplicateCheck::Sample;
        case XMP_INST_DCT_INST: return ir::DuplicateCheck::Instrument;
        default: return ir::DuplicateCheck::Off;
    }
}

ir::DuplicateAction toDuplicateAction(int value) {
    switch (value) {
        case XMP_INST_DCA_OFF: return ir::DuplicateAction::Off;
        case XMP_INST_DCA_FADE: return ir::DuplicateAction::Fade;
        default: return ir::DuplicateAction::Cut;
    }
}

ir::SubInstrument convertSubInstrument(const xmp_subinstrument& sub) {
    ir::SubInstrument out;
    out.sampleIndex = sub.sid;
    out.defaultVolume = sub.vol;
    out.globalVolume = sub.gvl;
    out.pan = sub.pan;
    out.transpose = sub.xpo;
    out.finetune = sub.fin;
    out.randomVolume = sub.rvv;
    out.initialCutoff = sub.ifc;
    out.initialResonance = sub.ifr;
    out.voice.newNoteAction = toNewNoteAction(sub.nna);
    out.voice.duplicateCheck = toDuplicateCheck(sub.dct);
    out.voice.duplicateAction = toDuplicateAction(sub.dca);
    out.vibrato.waveform = sub.vwf;
    // libxmp plays instrument vibrato at four times the public depth (XM
    // stores y_depth << 2). Checked against libxmp's per-tick pitchbend.
    out.vibrato.depth = sub.vde * 4;
    out.vibrato.rate = sub.vra;
    out.vibrato.sweep = sub.vsw;
    return out;
}

ir::Instrument convertInstrument(const xmp_instrument& instrument) {
    ir::Instrument out;
    out.name = fixedString(instrument.name, sizeof instrument.name);
    out.globalVolume = instrument.vol;
    out.fadeout = instrument.rls;
    out.volumeEnvelope = convertEnvelope(instrument.aei);
    out.panningEnvelope = convertEnvelope(instrument.pei);
    // libxmp keeps IT filter envelopes in the frequency slot, flagged as
    // filter envelopes. They drive the cutoff, not the pitch, so they are not
    // loaded as a pitch envelope.
    if ((instrument.fei.flg & XMP_ENVELOPE_FLT) == 0) {
        out.pitchEnvelope = convertEnvelope(instrument.fei);
    }
    out.keymap.reserve(XMP_MAX_KEYS);
    for (int key = 0; key < XMP_MAX_KEYS; ++key) {
        out.keymap.push_back({
            instrument.map[key].ins,
            instrument.map[key].xpo
        });
    }
    for (int index = 0; index < instrument.nsm; ++index) {
        out.subs.push_back(convertSubInstrument(instrument.sub[index]));
    }
    return out;
}

ir::Sample convertSample(
    const xmp_sample& sample,
    const std::optional<SustainLoopPoints>& sustain
) {
    ir::Sample out;
    out.name = fixedString(sample.name, sizeof sample.name);
    // libxmp leaves the data unloaded for some sample slots (unused IT
    // samples, for example), even when the header gives a length. Such a
    // sample has no audio, so its PCM stays empty.
    const std::size_t frames =
        sample.data != nullptr
            ? static_cast<std::size_t>(std::max(sample.len, 0))
            : 0;
    out.pcm.assign(frames, 0);
    if (frames > 0) {
        if ((sample.flg & XMP_SAMPLE_16BIT) != 0) {
            // libxmp stores 16-bit data in host byte order.
            std::memcpy(out.pcm.data(), sample.data,
                        frames * sizeof(std::int16_t));
        } else {
            const auto* bytes =
                reinterpret_cast<const std::int8_t*>(sample.data);
            for (std::size_t frame = 0; frame < frames; ++frame) {
                out.pcm[frame] =
                    static_cast<std::int16_t>(bytes[frame] * 256);
            }
        }
    }

    const bool looped = (sample.flg & XMP_SAMPLE_LOOP) != 0 &&
                        sample.lpe > sample.lps;
    if (looped) {
        out.loop = (sample.flg & XMP_SAMPLE_LOOP_BIDIR) != 0
            ? ir::LoopMode::PingPong
            : ir::LoopMode::Forward;
        out.loopStart = static_cast<std::uint32_t>(sample.lps);
        out.loopEnd = static_cast<std::uint32_t>(sample.lpe);
    } else if ((sample.flg & XMP_SAMPLE_SLOOP) != 0 && sustain.has_value() &&
               sustain->end > sustain->start &&
               sustain->end <= frames) {
        // With no main loop, the sustain loop is the loop: it holds while the
        // note is down. The part after it is not played; the release fade
        // covers the end of the note.
        out.loop = (sample.flg & XMP_SAMPLE_SLOOP_BIDIR) != 0
            ? ir::LoopMode::PingPong
            : ir::LoopMode::Forward;
        out.loopStart = sustain->start;
        out.loopEnd = sustain->end;
    }
    out.isOneShot = out.loop == ir::LoopMode::None;
    return out;
}

ir::Channel convertChannel(const xmp_channel& channel, int index) {
    ir::Channel out;
    out.name = "Channel " + std::to_string(index + 1);
    out.initialPan = channel.pan;
    out.initialVolume = channel.vol;
    return out;
}

Pattern convertPattern(const xmp_module& module, int patternIndex) {
    const xmp_pattern* source = module.xxp[patternIndex];
    Pattern out;
    out.rows = source->rows;
    const int channels = module.chn;
    out.cells.assign(
        static_cast<std::size_t>(out.rows) * static_cast<std::size_t>(channels),
        Cell{}
    );
    for (int channel = 0; channel < channels; ++channel) {
        const xmp_track* track = module.xxt[source->index[channel]];
        const int rows = std::min(out.rows, track->rows);
        for (int row = 0; row < rows; ++row) {
            const xmp_event& event = track->event[row];
            Cell& cell = out.cells[
                static_cast<std::size_t>(row) * channels + channel
            ];
            cell.note = event.note;
            cell.instrument = event.ins;
            cell.volume = event.vol;
            cell.effect = event.fxt;
            cell.effectParam = event.fxp;
            cell.volumeEffect = event.f2t;
            cell.volumeEffectParam = event.f2p;
        }
    }
    return out;
}

} // namespace

namespace {

std::uint32_t readLe32(const std::vector<std::uint8_t>& file, std::size_t offset) {
    return static_cast<std::uint32_t>(file[offset]) |
           (static_cast<std::uint32_t>(file[offset + 1]) << 8) |
           (static_cast<std::uint32_t>(file[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(file[offset + 3]) << 24);
}

} // namespace

std::vector<std::optional<SustainLoopPoints>> parseItSustainLoops(
    const std::vector<std::uint8_t>& file
) {
    // IT header: "IMPM", OrdNum at 0x20, InsNum at 0x22, SmpNum at 0x24. The
    // sample pointer table follows the orders and the instrument pointers,
    // and each IMPS header holds sloopbeg at +0x40 and sloopend at +0x44.
    constexpr std::size_t kHeaderEnd = 0xC0;
    constexpr std::size_t kSustainStart = 0x40;
    if (file.size() < kHeaderEnd || std::string_view(
            reinterpret_cast<const char*>(file.data()), 4) != "IMPM") {
        return {};
    }
    const std::size_t orders = file[0x20] | (file[0x21] << 8);
    const std::size_t instruments = file[0x22] | (file[0x23] << 8);
    const std::size_t samples = file[0x24] | (file[0x25] << 8);
    const std::size_t table = kHeaderEnd + orders + 4 * instruments;
    std::vector<std::optional<SustainLoopPoints>> loops(samples);
    if (table + 4 * samples > file.size()) {
        return loops;
    }
    for (std::size_t index = 0; index < samples; ++index) {
        const std::size_t header = readLe32(file, table + 4 * index);
        if (header + kSustainStart + 8 > file.size() ||
            std::string_view(reinterpret_cast<const char*>(file.data() + header), 4) != "IMPS") {
            continue;
        }
        SustainLoopPoints points;
        points.start = readLe32(file, header + kSustainStart);
        points.end = readLe32(file, header + kSustainStart + 4);
        if (points.end > points.start) {
            loops[index] = points;
        }
    }
    return loops;
}

TrackerModule loadTrackerModule(const std::string& path) {
    XmpContext context;
    std::vector<char> pathText(path.begin(), path.end());
    pathText.push_back('\0');
    const int status = xmp_load_module(context.get(), pathText.data());
    if (status < 0) {
        throw std::runtime_error(
            "libxmp could not load " + path +
            " (error " + std::to_string(-status) + ")"
        );
    }
    LoadedModule loaded(context.get());

    xmp_module_info info{};
    xmp_get_module_info(context.get(), &info);
    if (info.mod == nullptr) {
        throw std::runtime_error("libxmp returned no module data for " + path);
    }
    const xmp_module& module = *info.mod;
    const std::string problem = boundsProblem(module);
    if (!problem.empty()) {
        throw std::runtime_error(
            "Invalid tracker module " + path + ": " + problem
        );
    }

    TrackerModule out;
    out.formatName = module.type;
    out.format = formatFromTypeName(out.formatName, path);
    out.sourcePath = path;
    out.channelCount = module.chn;
    out.initialSpeed = module.spd;
    out.volumeBase = info.vol_base;
    out.linearFrequencies = linearFrequencyFlag(path, out.format);
    out.volumeSlidesEveryFrame = out.format == ir::SourceFormat::S3m &&
                                 s3mVolumeSlidesEveryFrame(path);
    out.restartPosition = module.rst;
    if (module.bpm <= 0) {
        throw std::runtime_error("Tracker module has no tempo: " + path);
    }

    out.orders.reserve(static_cast<std::size_t>(module.len));
    for (int position = 0; position < module.len; ++position) {
        out.orders.push_back(module.xxo[position]);
    }
    for (int sequence = 0; sequence < info.num_sequences; ++sequence) {
        out.sequences.push_back({
            info.seq_data[sequence].entry_point,
            info.seq_data[sequence].duration
        });
    }
    out.patterns.reserve(static_cast<std::size_t>(module.pat));
    for (int pattern = 0; pattern < module.pat; ++pattern) {
        out.patterns.push_back(convertPattern(module, pattern));
    }

    ir::Song& song = out.song;
    song.format = out.format;
    song.title = fixedString(module.name, sizeof module.name);
    song.sourcePath = path;
    song.ticksPerQuarter = ir::kTrackerTicksPerQuarter;
    TempoEvent tempo;
    tempo.tick = 0;
    tempo.bpm = module.bpm;
    song.tempo.push_back(tempo);
    for (int channel = 0; channel < module.chn; ++channel) {
        song.channels.push_back(convertChannel(module.xxc[channel], channel));
    }
    for (int index = 0; index < module.ins; ++index) {
        song.instruments.push_back(convertInstrument(module.xxi[index]));
    }
    std::vector<std::optional<SustainLoopPoints>> sustainLoops;
    if (out.format == ir::SourceFormat::It) {
        std::ifstream in(path, std::ios::binary);
        const std::vector<std::uint8_t> bytes(
            (std::istreambuf_iterator<char>(in)),
            std::istreambuf_iterator<char>()
        );
        sustainLoops = parseItSustainLoops(bytes);
    }
    for (int index = 0; index < module.smp; ++index) {
        const std::optional<SustainLoopPoints> sustain =
            static_cast<std::size_t>(index) < sustainLoops.size()
                ? sustainLoops[static_cast<std::size_t>(index)]
                : std::nullopt;
        song.samples.push_back(convertSample(module.xxs[index], sustain));
    }

    // A sub-instrument that names a sample slot the module lacks plays nothing.
    // A sample's rate comes from the first sub-instrument that plays it.
    // Some formats (MOD) keep the name on the instrument, so take it from there.
    // Sample names are used only when the sample has its own.
    std::vector<bool> rateSet(song.samples.size(), false);
    // XM, IT and S3M store c2spd in the instrument, so the base is 8363 Hz.
    // MOD samples take libxmp's Amiga-clock base.
    const double baseRate =
        out.format == ir::SourceFormat::Mod ? kModBaseRate : 8363.0;
    for (ir::Instrument& instrument : song.instruments) {
        for (ir::SubInstrument& sub : instrument.subs) {
            if (sub.sampleIndex < 0 ||
                static_cast<std::size_t>(sub.sampleIndex) >= song.samples.size()) {
                sub.sampleIndex = -1;
                continue;
            }
            ir::Sample& sample = song.samples[sub.sampleIndex];
            if (sample.name.empty()) {
                sample.name = instrument.name;
            }
            if (rateSet[sub.sampleIndex]) {
                continue;
            }
            sample.c5Speed = sampleRateFor(baseRate, sub.transpose, sub.finetune);
            rateSet[sub.sampleIndex] = true;
        }
    }
    return out;
}

} // namespace midi2spc::tracker
