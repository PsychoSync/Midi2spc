#include "midi2spc/PerVoiceSpcEncoder.h"

#include "midi2spc/BrrCodec.h"
#include "SpcAssembler.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace midi2spc {
namespace {

using spc_asm::Assembler;
namespace Op = PerVoiceOp;

// Millisecond offsets land on half-milliseconds for many tempos. A consistent
// upward bias keeps identical windows on identical timing (as the single
// stream encoder does).
constexpr double kTieBias = 1e-6;

// Direct page layout of the driver:
//   $10 voice being run (0..7)           $11 its S-DSP base (voice * 16)
//   $12 its voice bit (1 << voice)       $20+v/$28+v stream pointer lo/hi
//                                        (hi 0 = stream ended)
//   $30+v/$38+v wait counter lo/hi (ms)  $40+v/$48+v return pointer lo/hi
//   $50/$51 working stream pointer       $60/$61 wait scratch
//   $62-$65 operands                     $68-$6A sample table scratch
//   $70 KOFF shadow: voices released, kept until their next key-on, as the
//       single-stream driver keeps it (the release needs it to stay set)
//   $71 KON bits: this tick's notes, written once per tick after all voices
//   $76 ticks still to run
constexpr std::uint8_t kVoice = 0x10;
constexpr std::uint8_t kBase = 0x11;
constexpr std::uint8_t kMask = 0x12;
constexpr std::uint8_t kPtrLo = 0x20;
constexpr std::uint8_t kPtrHi = 0x28;
constexpr std::uint8_t kWaitLo = 0x30;
constexpr std::uint8_t kWaitHi = 0x38;
constexpr std::uint8_t kRetLo = 0x40;
constexpr std::uint8_t kRetHi = 0x48;
constexpr std::uint8_t kWorkPtr = 0x50;
constexpr std::uint8_t kWait = 0x60;
constexpr std::uint8_t kKoff = 0x70;
constexpr std::uint8_t kKon = 0x71;
constexpr std::uint8_t kTicks = 0x76;

// Writes one S-DSP register of the running voice: base + offset <- source.
void dspFrom(Assembler& a, std::uint8_t offset, std::uint8_t source) {
    a.bytes({0xE4, kBase});         // MOV A,$11
    a.bytes({0x60});                // CLRC
    a.bytes({0x88, offset});        // ADC A,#offset
    a.bytes({0xC4, 0xF2});          // MOV $F2,A
    a.bytes({0xE4, source});        // MOV A,source
    a.bytes({0xC4, 0xF3});          // MOV $F3,A
}

void fetchTo(Assembler& a, std::uint8_t page) {
    a.jump(0x3F, "fetch");          // CALL fetch
    a.bytes({0xC4, page});          // MOV page,A
}

// Pitch registers of the running voice from two operand bytes.
void pitchFrom(Assembler& a, std::uint8_t low, std::uint8_t high) {
    dspFrom(a, 2, low);
    dspFrom(a, 3, high);
}

// Marks the running voice for key-on at the end of the tick. Its key-off bit is
// cleared, as the single-stream driver does: key-off and key-on for one voice
// in the same write would cancel the new note.
void markKeyed(Assembler& a) {
    a.bytes({0xE4, kMask});         // MOV A,mask
    a.bytes({0x48, 0xFF});          // EOR A,#$FF
    a.bytes({0x24, kKoff});         // AND A,$70
    a.bytes({0xC4, kKoff});         // MOV $70,A
    a.bytes({0xE4, kKon});          // MOV A,$71
    a.bytes({0x04, kMask});         // OR A,mask
    a.bytes({0xC4, kKon});          // MOV $71,A
}

// Marks the running voice for key-off at the end of the tick.
void markKeyedOff(Assembler& a) {
    a.bytes({0xE4, kKoff});         // MOV A,$70
    a.bytes({0x04, kMask});         // OR A,mask
    a.bytes({0xC4, kKoff});         // MOV $70,A
}

// The per-voice interpreter. Each tick visits voices 0..7 in order; a voice
// whose wait has run out executes its opcodes until one waits or it ends.
// Key-off and key-on bits gather during the tick and are written together at
// its end, so simultaneous notes start on the same sample.
std::vector<std::uint8_t> assemblePerVoiceCode(
    const SpcDriverParameters& parameters,
    const std::vector<std::uint8_t>& sampleTable,
    const std::array<std::uint16_t, 8>& streamAddresses
) {
    Assembler a(parameters.driverAddress);
    const HardwareEchoParameters& echo = parameters.echo;
    a.dspWrite(0x0C, 0x7F);
    a.dspWrite(0x1C, 0x7F);
    a.dspWrite(0x2C, static_cast<std::uint8_t>(echo.evolLeft));
    a.dspWrite(0x3C, static_cast<std::uint8_t>(echo.evolRight));
    a.dspWrite(0x0D, static_cast<std::uint8_t>(echo.efb));
    a.dspWrite(0x5D, static_cast<std::uint8_t>(parameters.directoryAddress >> 8));
    a.dspWrite(0x7D, static_cast<std::uint8_t>(echo.edl));
    a.dspWrite(0x4D, parameters.echoDefault);
    a.dspWrite(0x6C, parameters.noiseClock);
    for (int index = 0; index < 8; ++index) {
        a.dspWrite(
            static_cast<std::uint8_t>(0x0F + index * 0x10),
            static_cast<std::uint8_t>(echo.fir[index])
        );
    }
    a.bytes({0x8F, 0x08, 0xFA});    // timer 0 divisor 8: 1 kHz tick
    a.bytes({0x8F, 0x01, 0xF1});    // enable timer 0

    // Wait counters start at zero. X counts 7 down to 0.
    a.bytes({0xCD, 0x07});          // MOV X,#7
    a.label("clear");
    a.bytes({0xE8, 0x00});          // MOV A,#0
    a.bytes({0xD4, kWaitLo});       // MOV waitLo+X,A
    a.bytes({0xD4, kWaitHi});       // MOV waitHi+X,A
    a.bytes({0x1D});                // DEC X
    a.branch(0x10, "clear");        // BPL clear

    // Each stream's start address.
    for (int voice = 0; voice < 8; ++voice) {
        const std::string name = "stream" + std::to_string(voice);
        a.bytes({0x8F});
        a.lowByte(name);
        a.bytes({static_cast<std::uint8_t>(kPtrLo + voice)});
        a.bytes({0x8F});
        a.highByte(name);
        a.bytes({static_cast<std::uint8_t>(kPtrHi + voice)});
    }

    // Each pass takes the ticks counted since the last read and runs one of
    // them. The 4-bit counter is read after every tick, so it can never wrap
    // and drop ticks, however long a busy tick takes.
    a.label("poll");
    a.bytes({0xE4, 0xFD});          // MOV A,$FD
    a.bytes({0x60});                // CLRC
    a.bytes({0x84, kTicks});        // ADC A,$76
    a.bytes({0xC4, kTicks});        // MOV $76,A
    a.branch(0xF0, "poll");         // BEQ poll
    a.label("tick");
    a.bytes({0x8F, 0x00, kVoice});  // MOV $10,#0
    a.label("voice");
    a.bytes({0xF8, kVoice});        // MOV X,$10
    a.bytes({0xF4, kPtrHi});        // MOV A,ptrHi+X
    a.branch(0xD0, "active");       // BNE active
    a.jump(0x5F, "next");           // stream ended
    a.label("active");
    a.bytes({0xF4, kWaitLo});       // MOV A,waitLo+X
    a.bytes({0xC4, kWait});         // MOV $60,A
    a.bytes({0xF4, kWaitHi});       // MOV A,waitHi+X
    a.bytes({0xC4, kWait + 1});     // MOV $61,A
    a.bytes({0xE4, kWait});         // MOV A,$60
    a.bytes({0x04, kWait + 1});     // OR A,$61: zero when no wait
    a.branch(0xD0, "count");        // BNE count
    a.jump(0x5F, "run");
    a.label("count");
    a.bytes({0x1A, kWait});         // DECW $60
    a.branch(0xD0, "store");        // BNE store: still waiting
    a.jump(0x5F, "run");            // the wait has run out
    a.label("store");
    a.bytes({0xE4, kWait});         // MOV A,$60
    a.bytes({0xD4, kWaitLo});       // MOV waitLo+X,A
    a.bytes({0xE4, kWait + 1});     // MOV A,$61
    a.bytes({0xD4, kWaitHi});       // MOV waitHi+X,A
    a.jump(0x5F, "next");
    a.label("run");
    a.bytes({0xE8, 0x00});          // MOV A,#0
    a.bytes({0xD4, kWaitLo});       // MOV waitLo+X,A
    a.bytes({0xD4, kWaitHi});       // MOV waitHi+X,A
    a.bytes({0xF4, kPtrLo});        // MOV A,ptrLo+X
    a.bytes({0xC4, kWorkPtr});      // MOV $50,A
    a.bytes({0xF4, kPtrHi});        // MOV A,ptrHi+X
    a.bytes({0xC4, kWorkPtr + 1});  // MOV $51,A
    a.bytes({0x7D, 0x1C, 0x1C, 0x1C, 0x1C});  // MOV A,X; ASL x4: base
    a.bytes({0xC4, kBase});         // MOV $11,A
    a.jump(0xF5, "masks");          // MOV A,!masks+X
    a.bytes({0xC4, kMask});         // MOV $12,A

    a.label("runOp");
    a.bytes({0x8D, 0x00});          // MOV Y,#0
    a.bytes({0xF7, kWorkPtr});      // MOV A,[$50]+Y
    a.branch(0x30, "shortWait");    // BMI shortWait
    a.bytes({0x3A, kWorkPtr});      // INCW $50
    a.bytes({0x68, 0x0F});          // CMP A,#15
    a.branch(0xB0, "invalid");      // BCS invalid
    a.bytes({0x1C});                // ASL A
    a.bytes({0x5D});                // MOV X,A
    a.jump(0x1F, "table");          // JMP [table+X]
    a.label("invalid");
    a.jump(0x5F, "endVoice");       // unknown opcode ends the voice

    a.label("shortWait");
    a.bytes({0x3A, kWorkPtr});      // INCW $50
    a.bytes({0x28, 0x7F});          // AND A,#$7F
    a.bytes({0xC4, kWait});         // MOV $60,A
    a.bytes({0x8F, 0x00, kWait + 1});  // MOV $61,#0
    a.jump(0x5F, "yield");

    // Opcode handlers. Each continues at runOp unless it waits or ends.
    a.label("endVoice");
    a.bytes({0xF8, kVoice});        // MOV X,$10
    a.bytes({0xE8, 0x00});          // MOV A,#0
    a.bytes({0xD4, kPtrHi});        // MOV ptrHi+X,A
    a.jump(0x5F, "next");

    a.label("hWait8");
    fetchTo(a, kWait);
    a.bytes({0x8F, 0x00, kWait + 1});  // MOV $61,#0
    a.jump(0x5F, "yield");

    a.label("hWait16");
    fetchTo(a, kWait);
    fetchTo(a, kWait + 1);
    a.jump(0x5F, "yield");

    // Stores the wait in $60/$61 and the working pointer for the voice.
    a.label("yield");
    a.bytes({0xF8, kVoice});        // MOV X,$10
    a.bytes({0xE4, kWait});         // MOV A,$60
    a.bytes({0xD4, kWaitLo});       // MOV waitLo+X,A
    a.bytes({0xE4, kWait + 1});     // MOV A,$61
    a.bytes({0xD4, kWaitHi});       // MOV waitHi+X,A
    a.bytes({0xE4, kWorkPtr});      // MOV A,$50
    a.bytes({0xD4, kPtrLo});        // MOV ptrLo+X,A
    a.bytes({0xE4, kWorkPtr + 1});  // MOV A,$51
    a.bytes({0xD4, kPtrHi});        // MOV ptrHi+X,A
    a.jump(0x5F, "next");

    a.label("hNoteOn");
    fetchTo(a, 0x62);
    fetchTo(a, 0x63);
    fetchTo(a, 0x64);
    fetchTo(a, 0x65);
    pitchFrom(a, 0x62, 0x63);
    dspFrom(a, 0, 0x64);
    dspFrom(a, 1, 0x65);
    markKeyed(a);
    a.jump(0x5F, "runOp");

    a.label("hNoteOnMono");
    fetchTo(a, 0x62);
    fetchTo(a, 0x63);
    fetchTo(a, 0x64);
    pitchFrom(a, 0x62, 0x63);
    dspFrom(a, 0, 0x64);
    dspFrom(a, 1, 0x64);
    markKeyed(a);
    a.jump(0x5F, "runOp");

    a.label("hNoteOnSameVol");
    fetchTo(a, 0x62);
    fetchTo(a, 0x63);
    pitchFrom(a, 0x62, 0x63);
    markKeyed(a);
    a.jump(0x5F, "runOp");

    a.label("hNoteOff");
    markKeyedOff(a);
    a.jump(0x5F, "runOp");

    // Exponential GAIN decay: ADSR off, so the level falls at the gain rate.
    a.label("hRelease");
    fetchTo(a, 0x64);
    a.bytes({0x8F, 0x00, 0x1C});    // $1C = 0
    dspFrom(a, 5, 0x1C);            // ADSR1 = 0: GAIN mode
    dspFrom(a, 7, 0x64);            // GAIN
    a.jump(0x5F, "runOp");

    // Loads SRCN, ADSR1, ADSR2 and GAIN from the table at index * 4.
    a.label("hSetSample");
    fetchTo(a, 0x68);
    a.bytes({0x8F, 0x00, 0x69});    // $69 = 0
    for (int shift = 0; shift < 2; ++shift) {
        a.bytes({0x0B, 0x68});      // ASL $68
        a.bytes({0x2B, 0x69});      // ROL $69
    }
    a.bytes({0xE4, 0x68});          // MOV A,$68
    a.bytes({0x60});                // CLRC
    a.bytes({0x88});                // ADC A,#low(table)
    a.lowByte("sampletable");
    a.bytes({0xC4, 0x68});          // MOV $68,A
    a.bytes({0xE4, 0x69});          // MOV A,$69
    a.bytes({0x88});                // ADC A,#high(table)
    a.highByte("sampletable");
    a.bytes({0xC4, 0x69});          // MOV $69,A
    a.bytes({0x8D, 0x00});          // MOV Y,#0
    for (std::uint8_t field = 0; field < 4; ++field) {
        a.bytes({0xF7, 0x68});      // MOV A,[$68]+Y
        a.bytes({0xC4, 0x6A});      // MOV $6A,A
        dspFrom(a, static_cast<std::uint8_t>(4 + field), 0x6A);
        a.bytes({0xFC});            // INC Y
    }
    a.jump(0x5F, "runOp");

    a.label("hSetPitch");
    fetchTo(a, 0x62);
    fetchTo(a, 0x63);
    pitchFrom(a, 0x62, 0x63);
    a.jump(0x5F, "runOp");

    a.label("hSetStereo");
    fetchTo(a, 0x64);
    fetchTo(a, 0x65);
    dspFrom(a, 0, 0x64);
    dspFrom(a, 1, 0x65);
    a.jump(0x5F, "runOp");

    a.label("hSetMono");
    fetchTo(a, 0x64);
    dspFrom(a, 0, 0x64);
    dspFrom(a, 1, 0x64);
    a.jump(0x5F, "runOp");

    // The return pointer is kept per voice; routines are not nested.
    a.label("hCall");
    fetchTo(a, 0x62);
    fetchTo(a, 0x63);
    a.bytes({0xF8, kVoice});        // MOV X,$10
    a.bytes({0xE4, kWorkPtr});      // MOV A,$50
    a.bytes({0xD4, kRetLo});        // MOV retLo+X,A
    a.bytes({0xE4, kWorkPtr + 1});  // MOV A,$51
    a.bytes({0xD4, kRetHi});        // MOV retHi+X,A
    a.bytes({0xE4, 0x62});          // MOV A,$62
    a.bytes({0xC4, kWorkPtr});      // MOV $50,A
    a.bytes({0xE4, 0x63});          // MOV A,$63
    a.bytes({0xC4, kWorkPtr + 1});  // MOV $51,A
    a.jump(0x5F, "runOp");

    a.label("hRet");
    a.bytes({0xF8, kVoice});        // MOV X,$10
    a.bytes({0xF4, kRetLo});        // MOV A,retLo+X
    a.bytes({0xC4, kWorkPtr});      // MOV $50,A
    a.bytes({0xF4, kRetHi});        // MOV A,retHi+X
    a.bytes({0xC4, kWorkPtr + 1});  // MOV $51,A
    a.jump(0x5F, "runOp");

    a.label("hJump");
    fetchTo(a, 0x62);
    fetchTo(a, 0x63);
    a.bytes({0xE4, 0x62});          // MOV A,$62
    a.bytes({0xC4, kWorkPtr});      // MOV $50,A
    a.bytes({0xE4, 0x63});          // MOV A,$63
    a.bytes({0xC4, kWorkPtr + 1});  // MOV $51,A
    a.jump(0x5F, "runOp");

    // The next voice, or the key-off and key-on writes once all eight ran.
    a.label("next");
    a.bytes({0xAB, kVoice});        // INC $10
    a.bytes({0xE4, kVoice});        // MOV A,$10
    a.bytes({0x68, 0x08});          // CMP A,#8
    a.branch(0xF0, "flush");        // BEQ flush
    a.jump(0x5F, "voice");
    a.label("flush");
    a.bytes({0x8F, 0x5C, 0xF2});    // MOV $F2,#$5C (KOFF: the shadow)
    a.bytes({0xE4, kKoff});         // MOV A,$70
    a.bytes({0xC4, 0xF3});          // MOV $F3,A
    a.bytes({0x8F, 0x4C, 0xF2});    // MOV $F2,#$4C (KON: this tick's notes)
    a.bytes({0xE4, kKon});          // MOV A,$71
    a.bytes({0xC4, 0xF3});          // MOV $F3,A
    a.bytes({0xE8, 0x00});          // MOV A,#0
    a.bytes({0xC4, kKon});          // MOV $71,A
    a.bytes({0x8B, kTicks});        // DEC $76
    a.jump(0x5F, "poll");

    // fetch: A = next byte of the working stream, pointer advanced.
    a.label("fetch");
    a.bytes({0x8D, 0x00});          // MOV Y,#0
    a.bytes({0xF7, kWorkPtr});      // MOV A,[$50]+Y
    a.bytes({0x3A, kWorkPtr});      // INCW $50
    a.bytes({0x6F});                // RET

    a.label("table");
    for (const char* handler : {
             "endVoice", "hWait8", "hWait16", "hNoteOn", "hNoteOnMono",
             "hNoteOnSameVol", "hNoteOff", "hRelease", "hSetSample",
             "hSetPitch", "hSetStereo", "hSetMono", "hCall", "hRet",
             "hJump"}) {
        a.address(handler);
    }
    a.label("masks");
    a.bytes({0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80});
    a.label("sampletable");
    a.raw(sampleTable);
    std::map<std::string, std::uint16_t> externals;
    for (int voice = 0; voice < 8; ++voice) {
        externals["stream" + std::to_string(voice)] =
            streamAddresses[static_cast<std::size_t>(voice)];
    }
    return a.finish(externals);
}

// Appends a wait of `milliseconds` (at least 1): one byte up to 127 ms, two
// up to 255, then three per 65,535 ms.
void appendWait(std::vector<std::uint8_t>& out, std::int64_t milliseconds) {
    while (milliseconds > 0) {
        if (milliseconds <= 127) {
            out.push_back(static_cast<std::uint8_t>(
                Op::ShortWait | milliseconds
            ));
            return;
        }
        if (milliseconds <= 255) {
            out.push_back(Op::Wait8);
            out.push_back(static_cast<std::uint8_t>(milliseconds));
            return;
        }
        const std::int64_t chunk =
            std::min<std::int64_t>(65'535, milliseconds);
        out.push_back(Op::Wait16);
        out.push_back(static_cast<std::uint8_t>(chunk & 0xFF));
        out.push_back(static_cast<std::uint8_t>(chunk >> 8));
        milliseconds -= chunk;
    }
}

// The bytes of one voice's stream, with the volume and sample state the
// driver holds. It is forgotten at a routine call, a return target or a loop
// target, because the driver registers are not known there.
class VoiceWriter {
public:
    explicit VoiceWriter(const std::vector<EncoderSample>* samples)
        : samples_(samples) {}

    std::vector<std::uint8_t> bytes;
    std::int64_t clock = 0;
    std::size_t noteOns = 0;

    // Waits until `milliseconds` on the stream's clock.
    void waitUntil(std::int64_t milliseconds) {
        if (milliseconds > clock) {
            appendWait(bytes, milliseconds - clock);
            clock = milliseconds;
        }
    }

    // Moves the clock on without emitting a wait (the time a routine call
    // covers).
    void advance(std::int64_t milliseconds) {
        clock += milliseconds;
    }

    void forget() {
        sampleIndex_ = -1;
        volumeKnown_ = false;
    }

    // Writes one event. Its time is taken relative to `origin`.
    void event(const CompactSequenceEvent& event, double origin) {
        waitUntil(std::llround(
            event.milliseconds - origin + kTieBias
        ));
        switch (event.op) {
            case CompactSequenceOp::NoteOff:
                if (event.value != 0) {
                    bytes.push_back(Op::Release);
                    bytes.push_back(static_cast<std::uint8_t>(event.value & 0xFF));
                    sampleIndex_ = -1;
                } else {
                    bytes.push_back(Op::NoteOff);
                }
                return;
            case CompactSequenceOp::Controller:
                if (event.controller == kTrackerStereoController) {
                    writeVolume(
                        std::clamp(event.velocityLeft, 0, 127),
                        std::clamp(event.velocityRight, 0, 127)
                    );
                } else if (event.controller == 7) {
                    const int value = std::clamp(event.value, 0, 127);
                    writeVolume(value, value);
                } else if (event.controller == 10) {
                    const int value = std::clamp(event.value, 0, 127);
                    writeVolume(value, 127 - value);
                }
                return;
            case CompactSequenceOp::PitchSlide: {
                const int word = pitchWordFor(
                    event.pitch,
                    static_cast<int>(event.sampleIndex),
                    static_cast<double>(event.value) / 256.0 +
                        event.transpose
                );
                bytes.push_back(Op::SetPitch);
                bytes.push_back(static_cast<std::uint8_t>(word & 0xFF));
                bytes.push_back(static_cast<std::uint8_t>(word >> 8));
                return;
            }
            case CompactSequenceOp::NoteOn:
                writeNoteOn(event);
                return;
            case CompactSequenceOp::Wait:
            case CompactSequenceOp::Transpose:
                return;
        }
    }

private:
    [[nodiscard]] const EncoderSample* sample(int index) const {
        if (index < 0 || static_cast<std::size_t>(index) >= samples_->size()) {
            return nullptr;
        }
        return &(*samples_)[static_cast<std::size_t>(index)];
    }

    [[nodiscard]] int pitchWordFor(int pitch, int index, double semitones) const {
        const EncoderSample* found = sample(index);
        if (found == nullptr) {
            return 0;
        }
        return brrPitchWord(
            found->pitchSource,
            pitch,
            semitones,
            found->fixedPercussionPitch
        );
    }

    void writeVolume(int left, int right) {
        if (volumeKnown_ && volumeLeft_ == left && volumeRight_ == right) {
            return;
        }
        if (left == right) {
            bytes.push_back(Op::SetMonoVol);
            bytes.push_back(static_cast<std::uint8_t>(left));
        } else {
            bytes.push_back(Op::SetStereoVol);
            bytes.push_back(static_cast<std::uint8_t>(left));
            bytes.push_back(static_cast<std::uint8_t>(right));
        }
        volumeKnown_ = true;
        volumeLeft_ = left;
        volumeRight_ = right;
    }

    void writeNoteOn(const CompactSequenceEvent& event) {
        const int index = static_cast<int>(event.sampleIndex);
        if (sampleIndex_ != index) {
            sampleIndex_ = index;
            bytes.push_back(Op::SetSample);
            bytes.push_back(static_cast<std::uint8_t>(index));
        }
        const int word = pitchWordFor(
            event.pitch,
            index,
            static_cast<double>(event.transpose)
        );
        const int velocity = std::clamp(event.velocity, 0, 127);
        const int left = event.velocityLeft >= 0
            ? std::clamp(event.velocityLeft, 0, 127)
            : velocity;
        const int right = event.velocityRight >= 0
            ? std::clamp(event.velocityRight, 0, 127)
            : velocity;
        const bool sameVolume =
            volumeKnown_ && volumeLeft_ == left && volumeRight_ == right;
        if (sameVolume) {
            bytes.push_back(Op::NoteOnSameVol);
        } else if (left == right) {
            bytes.push_back(Op::NoteOnMono);
        } else {
            bytes.push_back(Op::NoteOn);
        }
        bytes.push_back(static_cast<std::uint8_t>(word & 0xFF));
        bytes.push_back(static_cast<std::uint8_t>(word >> 8));
        if (!sameVolume) {
            bytes.push_back(static_cast<std::uint8_t>(left));
            if (left != right) {
                bytes.push_back(static_cast<std::uint8_t>(right));
            }
            volumeKnown_ = true;
            volumeLeft_ = left;
            volumeRight_ = right;
        }
        ++noteOns;
    }

    const std::vector<EncoderSample>* samples_;
    int sampleIndex_ = -1;
    bool volumeKnown_ = false;
    int volumeLeft_ = 0;
    int volumeRight_ = 0;
};

// One bar of the global compaction, expanded to the events it plays.
struct Window {
    double startMilliseconds = 0.0;
    double endMilliseconds = 0.0;
};

// Events of one voice in one window, with their call-time transposition.
using WindowEvents = std::vector<CompactSequenceEvent>;

// A window encoded as a routine: fresh state, relative times, and a Return.
std::vector<std::uint8_t> encodeRoutineBlock(
    const WindowEvents& events,
    const Window& window,
    const std::vector<EncoderSample>* samples
) {
    VoiceWriter writer(samples);
    for (const CompactSequenceEvent& event : events) {
        writer.event(event, window.startMilliseconds);
    }
    writer.waitUntil(std::llround(
        window.endMilliseconds - window.startMilliseconds + kTieBias
    ));
    writer.bytes.push_back(Op::Return);
    return std::move(writer.bytes);
}

// The stream of one voice. `routineAddresses[r]` is the start of routine r
// (or -1 when the window plays inline); `streamAddress` is where the stream
// starts, which the loop jump needs.
struct VoiceStream {
    std::vector<std::uint8_t> bytes;
    std::size_t loopOffset = 0;
    bool loops = false;
};

VoiceStream encodeVoiceStream(
    const std::vector<Window>& windows,
    const std::vector<std::vector<WindowEvents>>& voiceWindows,
    int voice,
    const std::vector<int>& routineOf,
    const std::vector<std::uint16_t>& routineAddresses,
    const std::vector<EncoderSample>* samples,
    const SpcDriverParameters& parameters,
    std::uint16_t streamAddress
) {
    VoiceWriter writer(samples);
    VoiceStream stream;
    const auto& loop = parameters.loop;
    std::size_t loopIndex = windows.size();
    if (loop.enabled) {
        for (std::size_t k = 0; k < windows.size(); ++k) {
            if (windows[k].startMilliseconds >= loop.startMilliseconds) {
                loopIndex = k;
                break;
            }
        }
    }
    std::int64_t loopTarget = 0;
    for (std::size_t k = 0; k < windows.size(); ++k) {
        const Window& window = windows[k];
        if (k == loopIndex) {
            // Every voice waits to the loop's first window and records its own
            // target there, so all eight wrap on the same millisecond.
            loopTarget = std::llround(window.startMilliseconds);
            writer.waitUntil(loopTarget);
            stream.loopOffset = writer.bytes.size();
            stream.loops = true;
            writer.forget();
        }
        const int routine = routineOf[k];
        if (routine >= 0) {
            const auto start = static_cast<std::int64_t>(
                std::llround(window.startMilliseconds)
            );
            writer.waitUntil(start);
            const auto address = routineAddresses[static_cast<std::size_t>(routine)];
            writer.bytes.push_back(Op::Call);
            writer.bytes.push_back(static_cast<std::uint8_t>(address & 0xFF));
            writer.bytes.push_back(static_cast<std::uint8_t>(address >> 8));
            writer.advance(
                std::llround(window.endMilliseconds - window.startMilliseconds + kTieBias)
            );
            writer.forget();
            continue;
        }
        for (const CompactSequenceEvent& event : voiceWindows[static_cast<std::size_t>(voice)][k]) {
            writer.event(event, 0.0);
        }
    }

    if (stream.loops) {
        // The song's end, then the wait that lines the wrap up with the loop
        // start, then the jump to this voice's loop target.
        writer.waitUntil(std::llround(loop.durationMilliseconds));
        appendWait(
            writer.bytes,
            loopTarget - std::llround(loop.startMilliseconds)
        );
        const auto target = static_cast<std::uint16_t>(
            streamAddress + stream.loopOffset
        );
        writer.bytes.push_back(Op::Jump);
        writer.bytes.push_back(static_cast<std::uint8_t>(target & 0xFF));
        writer.bytes.push_back(static_cast<std::uint8_t>(target >> 8));
    } else {
        writer.bytes.push_back(Op::End);
    }
    stream.bytes = std::move(writer.bytes);
    return stream;
}

// Four bytes per sample: SRCN, ADSR1, ADSR2, GAIN.
std::vector<std::uint8_t> buildPerVoiceSampleTable(
    const std::vector<EncoderSample>& samples
) {
    std::vector<std::uint8_t> table;
    table.reserve(samples.size() * 4);
    for (const EncoderSample& sample : samples) {
        table.push_back(static_cast<std::uint8_t>(sample.srcn));
        table.push_back(static_cast<std::uint8_t>(sample.adsr1));
        table.push_back(static_cast<std::uint8_t>(sample.adsr2));
        table.push_back(static_cast<std::uint8_t>(sample.gain));
    }
    return table;
}

} // namespace

bool perVoiceSupports(
    const std::vector<EncoderSample>& samples,
    const SpcDriverParameters& parameters
) {
    if (parameters.vibrato || parameters.perVoiceEcho ||
        parameters.extendedSamples || samples.size() > 256) {
        return false;
    }
    return std::none_of(
        samples.begin(),
        samples.end(),
        [](const EncoderSample& sample) { return sample.hardwareNoise; }
    );
}

SpcDriverImage encodePerVoiceDriver(
    const SequenceCompactionResult& compaction,
    const std::vector<EncoderSample>& samples,
    const SpcDriverParameters& parameters
) {
    SpcDriverImage image;
    image.perVoice = true;
    const std::vector<std::uint8_t> sampleTable =
        buildPerVoiceSampleTable(samples);
    // The code's size does not depend on the stream addresses it is given.
    const std::array<std::uint16_t, 8> unplaced{};
    const std::size_t codeBytes =
        assemblePerVoiceCode(parameters, sampleTable, unplaced).size();
    image.codeBytes = codeBytes;

    // Windows are the global bars. Each voice's events in a window come from
    // the bar that plays them, with a called bar's transposition applied.
    std::vector<Window> windows;
    std::vector<std::vector<WindowEvents>> voiceWindows(
        8, std::vector<WindowEvents>(compaction.mainBars.size())
    );
    std::map<int, std::size_t> pitchCounts;
    for (std::size_t k = 0; k < compaction.mainBars.size(); ++k) {
        const SequenceBar& bar = compaction.mainBars[k];
        windows.push_back({bar.startMilliseconds, bar.endMilliseconds});
        const bool call =
            bar.events.empty() && bar.signature < compaction.subroutines.size();
        const std::vector<CompactSequenceEvent>& source =
            call ? compaction.subroutines[bar.signature].events : bar.events;
        for (CompactSequenceEvent event : source) {
            if (call) {
                event.transpose += bar.transpose;
            }
            if (event.op == CompactSequenceOp::NoteOn) {
                ++pitchCounts[event.pitch + (call ? bar.transpose : 0)];
            }
            const int channel = std::clamp(event.channel, 0, 7);
            voiceWindows[static_cast<std::size_t>(channel)][k].push_back(event);
        }
    }

    // Windows that play the same bytes on any voice share one routine. A
    // routine costs its bytes once, plus a Return; each call costs three bytes
    // and leaves the voice's state unknown, which the next note pays for.
    std::map<std::vector<std::uint8_t>, std::vector<std::pair<int, std::size_t>>> groups;
    for (int voice = 0; voice < 8; ++voice) {
        for (std::size_t k = 0; k < windows.size(); ++k) {
            if (voiceWindows[static_cast<std::size_t>(voice)][k].empty()) {
                continue;
            }
            groups[encodeRoutineBlock(
                voiceWindows[static_cast<std::size_t>(voice)][k],
                windows[k],
                &samples
            )].emplace_back(voice, k);
        }
    }
    std::vector<std::vector<std::uint8_t>> routineBytes;
    std::map<std::pair<int, std::size_t>, int> routineFor;
    for (const auto& [bytes, uses] : groups) {
        const auto count = static_cast<std::int64_t>(uses.size());
        const auto length = static_cast<std::int64_t>(bytes.size());
        if (count < 2 || count * (length - 1) - count * 6 - length <= 0) {
            continue;
        }
        const int routine = static_cast<int>(routineBytes.size());
        routineBytes.push_back(bytes);
        for (const auto& [voice, k] : uses) {
            routineFor[{voice, k}] = routine;
        }
    }

    // Routine addresses follow the code; the streams follow the routines. Each
    // stream's jump target is known when it is encoded, so one pass suffices.
    const std::uint32_t routineBase =
        static_cast<std::uint32_t>(parameters.driverAddress) +
        static_cast<std::uint32_t>(codeBytes);
    std::vector<std::uint16_t> routineAddresses;
    std::uint32_t cursor = routineBase;
    for (const std::vector<std::uint8_t>& bytes : routineBytes) {
        routineAddresses.push_back(static_cast<std::uint16_t>(cursor));
        cursor += static_cast<std::uint32_t>(bytes.size());
    }
    const auto streamsBase = static_cast<std::uint16_t>(cursor);

    std::vector<VoiceStream> streams;
    std::array<std::uint16_t, 8> streamAddresses{};
    std::uint32_t address = streamsBase;
    for (int voice = 0; voice < 8; ++voice) {
        std::vector<int> routineForVoice(windows.size(), -1);
        for (std::size_t k = 0; k < windows.size(); ++k) {
            const auto it = routineFor.find({voice, k});
            if (it != routineFor.end()) {
                routineForVoice[k] = it->second;
            }
        }
        streamAddresses[static_cast<std::size_t>(voice)] =
            static_cast<std::uint16_t>(address);
        VoiceStream stream = encodeVoiceStream(
            windows,
            voiceWindows,
            voice,
            routineForVoice,
            routineAddresses,
            &samples,
            parameters,
            static_cast<std::uint16_t>(address)
        );
        address += static_cast<std::uint32_t>(stream.bytes.size());
        streams.push_back(std::move(stream));
    }

    const std::vector<std::uint8_t> code =
        assemblePerVoiceCode(parameters, sampleTable, streamAddresses);
    if (code.size() != codeBytes) {
        throw std::logic_error("Per-voice driver size changed when placed");
    }
    image.bytes = code;
    for (const std::vector<std::uint8_t>& bytes : routineBytes) {
        image.bytes.insert(image.bytes.end(), bytes.begin(), bytes.end());
    }
    for (const VoiceStream& stream : streams) {
        image.bytes.insert(image.bytes.end(), stream.bytes.begin(), stream.bytes.end());
    }
    image.sequenceBytes = image.bytes.size() - image.codeBytes;
    image.subroutineCount = routineBytes.size();
    image.emittedPitchCounts = std::move(pitchCounts);
    std::size_t noteOns = 0;
    for (const auto& perVoice : voiceWindows) {
        for (const WindowEvents& events : perVoice) {
            for (const CompactSequenceEvent& event : events) {
                noteOns += event.op == CompactSequenceOp::NoteOn ? 1 : 0;
            }
        }
    }
    image.emittedNoteOnCount = noteOns;
    return image;
}

} // namespace midi2spc
