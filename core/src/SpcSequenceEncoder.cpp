#include "midi2spc/SpcSequenceEncoder.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <initializer_list>
#include <limits>
#include <map>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

namespace midi2spc {
namespace {

// Minimal SPC700 assembler. Branch and address operands are written as
// labels and resolved once the whole driver layout is known.
class Assembler {
public:
    explicit Assembler(std::uint16_t origin)
        : origin_(origin) {}

    void bytes(std::initializer_list<std::uint8_t> values) {
        code_.insert(code_.end(), values);
    }

    void raw(const std::vector<std::uint8_t>& values) {
        code_.insert(code_.end(), values.begin(), values.end());
    }

    void label(const std::string& name) {
        labels_[name] = code_.size();
    }

    // Opcode followed by a relative branch displacement to `target`.
    void branch(std::uint8_t opcode, const std::string& target) {
        code_.push_back(opcode);
        fixups_.push_back({code_.size(), target, Kind::Relative});
        code_.push_back(0);
    }

    // Opcode followed by a 16-bit absolute address.
    void jump(std::uint8_t opcode, const std::string& target) {
        code_.push_back(opcode);
        address(target);
    }

    void address(const std::string& target) {
        fixups_.push_back({code_.size(), target, Kind::Absolute});
        code_.push_back(0);
        code_.push_back(0);
    }

    void lowByte(const std::string& target) {
        fixups_.push_back({code_.size(), target, Kind::Low});
        code_.push_back(0);
    }

    void highByte(const std::string& target) {
        fixups_.push_back({code_.size(), target, Kind::High});
        code_.push_back(0);
    }

    // MOV dp,#imm (opcode 8F, immediate, then direct page address).
    void moveImmediate(std::uint8_t page, std::uint8_t value) {
        bytes({0x8F, value, page});
    }

    // Writes one S-DSP register through $F2/$F3.
    void dspWrite(std::uint8_t reg, std::uint8_t value) {
        moveImmediate(0xF2, reg);
        moveImmediate(0xF3, value);
    }

    std::vector<std::uint8_t> finish(
        const std::map<std::string, std::uint16_t>& externals
    ) const {
        std::vector<std::uint8_t> result = code_;
        for (const Fixup& fixup : fixups_) {
            const std::uint16_t target = resolve(fixup.label, externals);
            switch (fixup.kind) {
                case Kind::Relative: {
                    const long displacement =
                        static_cast<long>(target) -
                        (static_cast<long>(origin_) +
                         static_cast<long>(fixup.at) + 1);
                    if (displacement < -128 || displacement > 127) {
                        throw std::logic_error(
                            "SPC driver branch out of range: " +
                            fixup.label
                        );
                    }
                    result[fixup.at] = static_cast<std::uint8_t>(
                        displacement & 0xFF
                    );
                    break;
                }
                case Kind::Absolute:
                    result[fixup.at] =
                        static_cast<std::uint8_t>(target & 0xFF);
                    result[fixup.at + 1] =
                        static_cast<std::uint8_t>(target >> 8);
                    break;
                case Kind::Low:
                    result[fixup.at] =
                        static_cast<std::uint8_t>(target & 0xFF);
                    break;
                case Kind::High:
                    result[fixup.at] =
                        static_cast<std::uint8_t>(target >> 8);
                    break;
            }
        }
        return result;
    }

private:
    enum class Kind { Relative, Absolute, Low, High };
    struct Fixup {
        std::size_t at = 0;
        std::string label;
        Kind kind = Kind::Absolute;
    };

    [[nodiscard]] std::uint16_t resolve(
        const std::string& name,
        const std::map<std::string, std::uint16_t>& externals
    ) const {
        const auto local = labels_.find(name);
        if (local != labels_.end()) {
            return static_cast<std::uint16_t>(
                origin_ + local->second
            );
        }
        const auto external = externals.find(name);
        if (external != externals.end()) {
            return external->second;
        }
        throw std::logic_error("Undefined SPC driver label: " + name);
    }

    std::uint16_t origin_ = 0;
    std::vector<std::uint8_t> code_;
    std::map<std::string, std::size_t> labels_;
    std::vector<Fixup> fixups_;
};

// Interpreter entry state, direct page variables:
//   $10/$11  sequence pointer
//   $12      KOFF shadow (keys released)
//   $13/$14  operand scratch or patch address
//   $15      channel base register (channel * 0x10)
//   $16      channel key mask (1 << channel)
//   $17      velocity or value scratch
//   $18      NON (noise enable) shadow
//   $19      right volume scratch
//   $1A/$1B  SetVoice noise mask operands
//   $1C      Release ADSR1 scratch (free; must not be $18)
//   $1D/$1E  Wait: milliseconds remaining, timer ticks being consumed
//   $1F      EON shadow (echo send per voice)
//   $20      family opcode being run
//   $21      family volume flag: 1 keeps the channel's current volume
//   $E0-$E3  vibrato scratch: magnitude, offset, pitch low/high (and direction)
//   $E4      vibrato divider: batches of ticks until the next update
//   $40-$7F  per channel, 8 bytes at channel * 8 (X): +0 vibrato active,
//            +1/+2 phase, +3/+4 phase step, +5/+6 base pitch
void dspFromBase(Assembler& a, std::uint8_t offset, std::uint8_t source) {
    a.bytes({0xE4, 0x15});          // MOV A,$15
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

// $16 = 1 << channel, from the channel base in $15 (base = channel * 0x10).
void channelMask(Assembler& a) {
    a.bytes({0xE4, 0x15});          // MOV A,$15
    a.bytes({0x5C, 0x5C, 0x5C, 0x5C});  // LSR A x4: channel
    a.bytes({0x5D});                // MOV X,A
    a.jump(0xF5, "masks");          // MOV A,!masks+X
    a.bytes({0xC4, 0x16});          // MOV $16,A
}

std::vector<std::uint8_t> assembleInterpreter(
    const SpcDriverParameters& parameters,
    std::uint16_t mainAddress,
    const std::vector<std::uint8_t>& sampleTable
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
    if (parameters.perVoiceEcho) {
        a.moveImmediate(0x1F, parameters.echoDefault);
    }
    if (parameters.vibrato) {
        a.moveImmediate(0xE4, 1);
    }
    a.dspWrite(0x6C, parameters.noiseClock);
    for (int index = 0; index < 8; ++index) {
        a.dspWrite(
            static_cast<std::uint8_t>(0x0F + index * 0x10),
            static_cast<std::uint8_t>(echo.fir[index])
        );
    }
    a.bytes({0x8F, 0x08, 0xFA});    // timer 0 divisor 8: 1 kHz tick
    a.bytes({0x8F, 0x01, 0xF1});    // enable timer 0

    a.bytes({0x8F});
    a.lowByte("main");
    a.bytes({0x10});                // MOV $10,#low(main)
    a.bytes({0x8F});
    a.highByte("main");
    a.bytes({0x11});                // MOV $11,#high(main)
    a.bytes({0x8F, 0x00, 0x12});    // KOFF shadow = 0
    a.bytes({0x8F, 0x00, 0x18});    // NON shadow = 0
    a.jump(0x5F, "loop");           // JMP loop

    // Dispatch. A set high bit is a short wait, 0x40 and up are channel
    // families, and the rest index the handler table by 2 * opcode. MOV sets
    // the sign flag before INCW changes it, so BMI tests the opcode itself.
    a.label("loop");
    a.bytes({0x8D, 0x00});          // MOV Y,#0
    a.bytes({0xF7, 0x10});          // MOV A,[$10]+Y
    a.branch(0x30, "shortWait");    // BMI shortWait
    a.bytes({0x3A, 0x10});          // INCW $10
    a.bytes({0x68, 0x40});          // CMP A,#$40
    a.branch(0xB0, "family");       // BCS family
    a.bytes({0x68, 0x0D});          // CMP A,#13
    a.branch(0xB0, "invalid");      // BCS invalid
    a.bytes({0x1C});                // ASL A
    a.bytes({0x5D});                // MOV X,A
    a.jump(0x1F, "table");          // JMP [table+X]
    a.label("invalid");
    a.jump(0x5F, "end");            // JMP end: unknown opcode stops playback

    // Short wait: the low seven bits are the milliseconds.
    a.label("shortWait");
    a.bytes({0x3A, 0x10});          // INCW $10
    a.bytes({0x28, 0x7F});          // AND A,#$7F
    a.bytes({0xC4, 0x1D});          // MOV $1D,A (ms remaining)
    a.jump(0x5F, "waitTick");       // JMP waitTick

    // Channel family: $20 keeps the opcode, $15 becomes the channel base, and
    // X indexes the family table by kind.
    a.label("family");
    a.bytes({0xC4, 0x20});          // MOV $20,A
    a.bytes({0x5C, 0x5C, 0x5C});    // LSR A x3: kind
    a.bytes({0x28, 0x07});          // AND A,#7
    a.bytes({0x1C});                // ASL A
    a.bytes({0x5D});                // MOV X,A
    a.bytes({0xE4, 0x20});          // MOV A,$20
    a.bytes({0x28, 0x07});          // AND A,#7: channel
    a.bytes({0x1C, 0x1C, 0x1C, 0x1C});  // ASL A x4: channel * 16
    a.bytes({0xC4, 0x15});          // MOV $15,A
    a.jump(0x1F, "familyTable");    // JMP [familyTable+X]

    // fetch: A = next sequence byte, pointer advanced.
    a.label("fetch");
    a.bytes({0x8D, 0x00});          // MOV Y,#0
    a.bytes({0xF7, 0x10});          // MOV A,[$10]+Y
    a.bytes({0x3A, 0x10});          // INCW $10
    a.bytes({0x6F});                // RET

    // End: spin forever once the sequence is finished.
    a.label("end");
    a.bytes({0x2F, 0xFE});          // BRA self

    // Wait n milliseconds on timer 0 (one tick per millisecond). $FD counts
    // the ticks since it was last read, including ticks that passed while the
    // driver was busy with events. Every counted tick is used, so processing
    // time does not add to the wait: the schedule stays on the timer clock.
    a.label("wait");
    a.jump(0x3F, "fetch");
    a.bytes({0xC4, 0x1D});          // MOV $1D,A (ms remaining)
    a.label("waitTick");
    a.bytes({0xE4, 0xFD});          // MOV A,$FD (ticks since last read)
    a.branch(0xF0, "waitTick");     // BEQ waitTick
    a.bytes({0xC4, 0x1E});          // MOV $1E,A (ticks to consume)
    if (parameters.vibrato) {
        // Vibrato updates once every four batches of ticks.
        a.bytes({0x8B, 0xE4});      // DEC $E4
        a.branch(0xD0, "vibSkip");  // BNE vibSkip
        a.bytes({0x8F, 0x04, 0xE4});  // MOV $E4,#4
        a.jump(0x3F, "vib");        // CALL vib
        a.label("vibSkip");
    }
    a.label("waitCount");
    a.bytes({0x8B, 0x1D});          // DEC $1D
    a.branch(0xF0, "waitDone");     // BEQ waitDone
    a.bytes({0x8B, 0x1E});          // DEC $1E
    a.branch(0xD0, "waitCount");    // BNE waitCount
    a.branch(0x2F, "waitTick");     // BRA waitTick: ticks used up, wait on
    a.label("waitDone");
    a.jump(0x5F, "loop");

    // Family kind 1, NoteOn: pitch, left and right volume. The channel base
    // is set by the dispatcher.
    a.label("fNote");
    fetchTo(a, 0x13);
    fetchTo(a, 0x14);
    fetchTo(a, 0x17);
    fetchTo(a, 0x19);
    channelMask(a);
    a.bytes({0x8F, 0x00, 0x21});    // $21 = 0: write the volume
    a.jump(0x5F, "noteset");

    // Kind 2, NoteOnMono: one volume byte for both channels.
    a.label("fNoteMono");
    fetchTo(a, 0x13);
    fetchTo(a, 0x14);
    fetchTo(a, 0x17);
    a.bytes({0xE4, 0x17});          // MOV A,volume
    a.bytes({0xC4, 0x19});          // MOV $19,A (right volume)
    channelMask(a);
    a.bytes({0x8F, 0x00, 0x21});    // $21 = 0: write the volume
    a.jump(0x5F, "noteset");

    // Kind 3, NoteOnSameVol: the volume registers already hold the channel's
    // volume, so the note writes only pitch and key-on.
    a.label("fNoteSameVol");
    fetchTo(a, 0x13);
    fetchTo(a, 0x14);
    channelMask(a);
    a.bytes({0x8F, 0x01, 0x21});    // $21 = 1: keep the volume
    a.jump(0x5F, "noteset");

    a.label("noteset");
    a.bytes({0xE4, 0x16});          // MOV A,mask
    a.bytes({0x48, 0xFF});          // EOR A,#$FF
    a.bytes({0x24, 0x12});          // AND A,$12
    a.bytes({0xC4, 0x12});          // MOV $12,A (clear this key-off bit)
    a.bytes({0x8F, 0x5C, 0xF2});    // MOV $F2,#$5C (KOFF)
    a.bytes({0xC4, 0xF3});          // MOV $F3,A
    // The pitch is the channel's vibrato base.
    if (parameters.vibrato) {
        a.bytes({0xE4, 0x15, 0x5C, 0x5D});  // X = channel * 8
        a.bytes({0xE4, 0x13, 0xD4, 0x45});  // base pitch low
        a.bytes({0xE4, 0x14, 0xD4, 0x46});  // base pitch high
    }
    dspFromBase(a, 2, 0x13);        // pitch low
    dspFromBase(a, 3, 0x14);        // pitch high
    a.bytes({0xE4, 0x21});          // MOV A,$21 (keep the volume?)
    a.branch(0xD0, "noteKon");      // BNE noteKon
    dspFromBase(a, 0, 0x17);        // left volume
    dspFromBase(a, 1, 0x19);        // right volume
    a.label("noteKon");
    a.bytes({0x8F, 0x4C, 0xF2});    // MOV $F2,#$4C (KON)
    a.bytes({0xE4, 0x16});          // MOV A,mask
    a.bytes({0xC4, 0xF3});          // MOV $F3,A
    a.jump(0x5F, "loop");

    // Family kind 4, PitchSet: writes the channel's pitch registers.
    a.label("fPitch");
    fetchTo(a, 0x13);
    fetchTo(a, 0x14);
    dspFromBase(a, 2, 0x13);
    dspFromBase(a, 3, 0x14);
    a.jump(0x5F, "loop");

    // Kind 5, VolumeSet: writes the channel's left and right volume.
    a.label("fVolume");
    fetchTo(a, 0x17);
    fetchTo(a, 0x19);
    dspFromBase(a, 0, 0x17);
    dspFromBase(a, 1, 0x19);
    a.jump(0x5F, "loop");

    // Kind 0, NoteOff: key off the channel.
    a.label("fNoff");
    channelMask(a);
    a.bytes({0xE4, 0x12});          // MOV A,$12
    a.bytes({0x04, 0x16});          // OR A,mask
    a.bytes({0xC4, 0x12});          // MOV $12,A
    a.bytes({0x8F, 0x5C, 0xF2});    // MOV $F2,#$5C (KOFF)
    a.bytes({0xC4, 0xF3});          // MOV $F3,A
    a.jump(0x5F, "loop");

    // Kind 7, Release: leave key-on, switch to GAIN mode (ADSR disabled)
    // so the level decays exponentially at the rate in gain.
    a.label("fRelease");
    fetchTo(a, 0x17);
    // Scratch is $1C, not $18: $18 is the NON shadow, and clobbering it
    // turns off hardware noise on every voice.
    a.bytes({0x8F, 0x00, 0x1C});    // $1C = 0
    dspFromBase(a, 5, 0x1C);        // ADSR1 = 0: GAIN mode
    dspFromBase(a, 7, 0x17);        // GAIN = exponential decrease
    a.jump(0x5F, "loop");

    // Call lo, hi: push the return pointer and jump.
    a.label("call");
    fetchTo(a, 0x13);
    fetchTo(a, 0x14);
    a.bytes({0xE4, 0x10, 0x2D});    // PUSH $10
    a.bytes({0xE4, 0x11, 0x2D});    // PUSH $11
    a.bytes({0xE4, 0x13, 0xC4, 0x10});  // $10 = target low
    a.bytes({0xE4, 0x14, 0xC4, 0x11});  // $11 = target high
    a.jump(0x5F, "loop");

    // Jump lo, hi: continue the sequence at lo/hi (the loop back to the start).
    a.label("jump");
    fetchTo(a, 0x13);
    fetchTo(a, 0x14);
    a.bytes({0xE4, 0x13, 0xC4, 0x10});  // $10 = target low
    a.bytes({0xE4, 0x14, 0xC4, 0x11});  // $11 = target high
    a.jump(0x5F, "loop");

    // Return: restore the pointer pushed by Call.
    a.label("ret");
    a.bytes({0xAE, 0xC4, 0x11});    // POP A; $11 = A
    a.bytes({0xAE, 0xC4, 0x10});    // POP A; $10 = A
    a.jump(0x5F, "loop");

    // Patch lo, hi, value: write one ARAM byte (used by transposed calls).
    a.label("patch");
    fetchTo(a, 0x13);
    fetchTo(a, 0x14);
    a.jump(0x3F, "fetch");          // A = value
    a.bytes({0x8D, 0x00});          // MOV Y,#0
    a.bytes({0xD7, 0x13});          // MOV [$13]+Y,A
    a.jump(0x5F, "loop");

    // SetVoice base, srcn, adsr1, adsr2, gain.
    a.label("setvoice");
    fetchTo(a, 0x15);
    for (const std::uint8_t offset : {4, 5, 6, 7}) {
        a.jump(0x3F, "fetch");
        a.bytes({0xC4, 0x17});      // MOV $17,A
        dspFromBase(a, offset, 0x17);
    }
    fetchTo(a, 0x1A);               // clear mask
    fetchTo(a, 0x1B);               // set mask
    a.bytes({0xE4, 0x1A});          // MOV A,clear mask
    a.bytes({0x48, 0xFF});          // EOR A,#$FF
    a.bytes({0x24, 0x18});          // AND A,$18
    a.bytes({0x04, 0x1B});          // OR A,set mask
    a.bytes({0xC4, 0x18});          // MOV $18,A
    a.bytes({0x8F, 0x3D, 0xF2});    // MOV $F2,#$3D (NON)
    a.bytes({0xC4, 0xF3});          // MOV $F3,A
    a.jump(0x5F, "loop");

    // Kind 6, SetSample: the index is the only operand; the dispatcher set the
    // channel base.
    a.label("fSample");
    fetchTo(a, 0x13);
    a.bytes({0x8F, 0x00, 0x14});    // $14 = 0
    const int shifts = parameters.extendedSamples ? 3 : 2;
    for (int shift = 0; shift < shifts; ++shift) {
        a.bytes({0x0B, 0x13});      // ASL $13
        a.bytes({0x2B, 0x14});      // ROL $14
    }                               // $13/$14 = index * 4, or * 8
    a.bytes({0xE4, 0x13});          // MOV A,$13
    a.bytes({0x60});                // CLRC
    a.bytes({0x88});                // ADC A,#low(table)
    a.lowByte("sampletable");
    a.bytes({0xC4, 0x13});          // MOV $13,A
    a.bytes({0xE4, 0x14});          // MOV A,$14
    a.bytes({0x88});                // ADC A,#high(table)
    a.highByte("sampletable");
    a.bytes({0xC4, 0x14});          // MOV $14,A
    a.bytes({0x8D, 0x00});          // MOV Y,#0
    for (std::uint8_t field = 0; field < 4; ++field) {
        a.bytes({0xF7, 0x13});      // MOV A,[$13]+Y
        a.bytes({0xC4, 0x17});      // MOV $17,A
        dspFromBase(a, static_cast<std::uint8_t>(4 + field), 0x17);
        a.bytes({0xFC});            // INC Y
    }
    channelMask(a);                 // $16 = channel mask
    a.bytes({0xE4, 0x16});          // MOV A,mask
    a.bytes({0x48, 0xFF});          // EOR A,#$FF
    a.bytes({0x24, 0x18});          // AND A,$18
    a.bytes({0xC4, 0x18});          // MOV $18,A (no noise on this channel)
    a.bytes({0x8F, 0x3D, 0xF2});    // MOV $F2,#$3D (NON)
    a.bytes({0xC4, 0xF3});          // MOV $F3,A
    if (parameters.extendedSamples) {
        // Flags (Y = 4): bit 0 is the echo send, bit 1 enables vibrato.
        a.bytes({0xF7, 0x13});      // MOV A,[$13]+Y
        a.bytes({0xC4, 0x17});      // MOV $17,A
    }
    if (parameters.perVoiceEcho) {
        // Echo send: this voice's EON bit follows the flag.
        a.bytes({0xE4, 0x17});      // MOV A,flags
        a.bytes({0x28, 0x01});      // AND A,#$01
        a.branch(0xF0, "eonOff");   // BEQ eonOff
        a.bytes({0xE4, 0x16});      // MOV A,mask
        a.bytes({0x04, 0x1F});      // OR A,$1F
        a.branch(0x2F, "eonWrite"); // BRA eonWrite
        a.label("eonOff");
        a.bytes({0xE4, 0x16});      // MOV A,mask
        a.bytes({0x48, 0xFF});      // EOR A,#$FF
        a.bytes({0x24, 0x1F});      // AND A,$1F
        a.label("eonWrite");
        a.bytes({0xC4, 0x1F});      // MOV $1F,A (EON shadow)
        a.bytes({0x8F, 0x4D, 0xF2});  // MOV $F2,#$4D (EON)
        a.bytes({0xC4, 0xF3});      // MOV $F3,A
    }
    if (parameters.vibrato) {
        // Vibrato: X = channel * 8 indexes the channel's LFO state.
        a.bytes({0xE4, 0x15, 0x5C, 0x5D});  // X = channel * 8
        a.bytes({0xE4, 0x17});      // MOV A,flags
        a.bytes({0x28, 0x02});      // AND A,#$02
        a.branch(0xF0, "vibOff");   // BEQ vibOff
        a.bytes({0x8D, 0x05});      // MOV Y,#5
        a.bytes({0xF7, 0x13, 0xD4, 0x43});  // step low -> $43+X
        a.bytes({0x8D, 0x06});      // MOV Y,#6
        a.bytes({0xF7, 0x13, 0xD4, 0x44});  // step high -> $44+X
        a.bytes({0xE8, 0x00, 0xD4, 0x41, 0xD4, 0x42});  // phase = 0
        a.bytes({0xE8, 0x01, 0xD4, 0x40});  // active
        a.branch(0x2F, "setVibDone");  // BRA setVibDone
        a.label("vibOff");
        a.bytes({0xE8, 0x00, 0xD4, 0x40});  // active = 0
        a.label("setVibDone");
    }
    a.jump(0x5F, "loop");

    if (parameters.vibrato) {
        // Vibrato update, called from the wait loop. Each active channel's phase
        // advances by its step; a triangle from the phase's high byte gives the
        // magnitude 0..128 of the pitch offset. The offset is base * magnitude /
        // 8192 (about +/-27 cents at the peak), added or subtracted, and the
        // pitch registers are written. X runs from channel 7 down to channel 0.
        a.label("vib");
        a.bytes({0xCD, 0x38});          // MOV X,#56
        a.label("vibLoop");
        a.bytes({0xF4, 0x40});          // MOV A,active+X
        a.branch(0xD0, "vibActive");    // BNE vibActive
        a.jump(0x5F, "vibNext");        // JMP vibNext (channel not active)
        a.label("vibActive");
        a.bytes({0xF4, 0x41});          // MOV A,phase low+X
        a.bytes({0x60});                // CLRC
        a.bytes({0x94, 0x43});          // ADC A,step low+X
        a.bytes({0xD4, 0x41});          // MOV phase low+X,A
        a.bytes({0xF4, 0x42});          // MOV A,phase high+X
        a.bytes({0x94, 0x44});          // ADC A,step high+X
        a.bytes({0xD4, 0x42});          // MOV phase high+X,A
        a.bytes({0x1C});                // ASL A (carry = phase high bit 7)
        a.branch(0x90, "vibFold");      // BCC vibFold
        a.bytes({0x48, 0xFF});          // EOR A,#$FF
        a.label("vibFold");
        a.bytes({0x68, 0x7F});          // CMP A,#127 (carry when A >= 127)
        a.branch(0xB0, "vibUp");        // BCS vibUp
        a.bytes({0x8F, 0x00, 0xE2});    // MOV $E2,#0 (pitch falls)
        a.bytes({0x48, 0xFF});          // EOR A,#$FF
        a.bytes({0x60});                // CLRC
        a.bytes({0x88, 0x80});          // ADC A,#128 (A = 127 - triangle)
        a.branch(0x2F, "vibMagnitude"); // BRA vibMagnitude
        a.label("vibUp");
        a.bytes({0x8F, 0x01, 0xE2});    // MOV $E2,#1 (pitch rises)
        a.bytes({0x60});                // CLRC
        a.bytes({0x88, 0x81});          // ADC A,#129 (A = triangle - 127)
        a.label("vibMagnitude");
        a.bytes({0xC4, 0xE0});          // MOV $E0,A (magnitude)
        a.bytes({0xF4, 0x46});          // MOV A,base high+X
        a.bytes({0xFD});                // MOV Y,A
        a.bytes({0xE4, 0xE0});          // MOV A,$E0
        a.bytes({0xCF});                // MUL YA (Y = high byte, A = low byte)
        a.bytes({0x5C, 0x5C, 0x5C, 0x5C, 0x5C});  // LSR A x5: low >> 5
        a.bytes({0xC4, 0xE1});          // MOV $E1,A
        a.bytes({0xDD});                // MOV A,Y
        a.bytes({0x1C, 0x1C, 0x1C});    // ASL A x3: high << 3
        a.bytes({0x04, 0xE1});          // OR A,$E1
        a.bytes({0xC4, 0xE1});          // MOV $E1,A (offset)
        a.bytes({0xE4, 0xE2});          // MOV A,direction
        a.branch(0xF0, "vibDown");      // BEQ vibDown
        a.bytes({0xF4, 0x45});          // MOV A,base low+X
        a.bytes({0x60});                // CLRC
        a.bytes({0x84, 0xE1});          // ADC A,$E1
        a.bytes({0xC4, 0xE2});          // MOV $E2,A
        a.bytes({0xF4, 0x46});          // MOV A,base high+X
        a.bytes({0x88, 0x00});          // ADC A,#0
        a.bytes({0x68, 0x40});          // CMP A,#$40 (carry: past 14 bits)
        a.branch(0xB0, "vibClamp");     // BCS vibClamp
        a.bytes({0xC4, 0xE3});          // MOV $E3,A
        a.branch(0x2F, "vibWrite");     // BRA vibWrite
        a.label("vibClamp");
        a.bytes({0x8F, 0xFF, 0xE2});    // MOV $E2,#$FF
        a.bytes({0x8F, 0x3F, 0xE3});    // MOV $E3,#$3F
        a.branch(0x2F, "vibWrite");     // BRA vibWrite
        a.label("vibDown");
        a.bytes({0xF4, 0x45});          // MOV A,base low+X
        a.bytes({0x80});                // SETC
        a.bytes({0xA4, 0xE1});          // SBC A,$E1
        a.bytes({0xC4, 0xE2});          // MOV $E2,A
        a.bytes({0xF4, 0x46});          // MOV A,base high+X
        a.bytes({0xA8, 0x00});          // SBC A,#0
        a.bytes({0xC4, 0xE3});          // MOV $E3,A
        a.label("vibWrite");
        a.bytes({0x7D});                // MOV A,X
        a.bytes({0x1C});                // ASL A (channel base = channel * 16)
        a.bytes({0xC4, 0x15});          // MOV $15,A
        dspFromBase(a, 2, 0xE2);        // pitch low
        dspFromBase(a, 3, 0xE3);        // pitch high
        a.label("vibNext");
        a.bytes({0x7D});                // MOV A,X
        a.branch(0xF0, "vibDone");      // BEQ vibDone (channel 0 done)
        a.bytes({0x80});                // SETC
        a.bytes({0xA8, 0x08});          // SBC A,#8
        a.bytes({0x5D});                // MOV X,A
        a.jump(0x5F, "vibLoop");        // JMP vibLoop
        a.label("vibDone");
        a.bytes({0x6F});                // RET
    }

    // Single-operation dispatch table indexed by 2 * opcode. Opcodes without a
    // handler stop playback.
    a.label("table");
    for (const char* handler : {
             "end", "wait", "end", "end", "end",
             "call", "ret", "patch", "setvoice", "end",
             "end", "end", "jump"}) {
        a.address(handler);
    }
    // Family table indexed by 2 * kind.
    a.label("familyTable");
    for (const char* handler : {
             "fNoff", "fNote", "fNoteMono", "fNoteSameVol",
             "fPitch", "fVolume", "fSample", "fRelease"}) {
        a.address(handler);
    }

    // Channel masks by channel number, then the sample table.
    a.label("masks");
    a.bytes({0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80});
    a.label("sampletable");
    a.raw(sampleTable);

    return a.finish({{"main", mainAddress}});
}

// Byte size of the interpreter; independent of the addresses it contains.
std::size_t interpreterBytes(
    const SpcDriverParameters& parameters,
    const std::vector<std::uint8_t>& sampleTable
) {
    return assembleInterpreter(parameters, 0, sampleTable).size();
}

// Four bytes per sample: SRCN, ADSR1, ADSR2, GAIN. With extended samples,
// eight bytes: those four, then flags (bit 0 echo send, bit 1 vibrato), the
// vibrato step (16-bit, little-endian), and one spare byte. SetSample reads
// entry index * 4, or index * 8 when extended.
std::vector<std::uint8_t> buildSampleTable(
    const std::vector<EncoderSample>& samples,
    bool extended
) {
    const std::size_t stride = extended ? 8 : 4;
    std::vector<std::uint8_t> table;
    table.reserve(samples.size() * stride);
    for (const EncoderSample& sample : samples) {
        const int step = sample.vibratoStep;
        table.push_back(static_cast<std::uint8_t>(sample.srcn));
        table.push_back(static_cast<std::uint8_t>(sample.adsr1));
        table.push_back(static_cast<std::uint8_t>(sample.adsr2));
        table.push_back(static_cast<std::uint8_t>(sample.gain));
        if (!extended) {
            continue;
        }
        table.push_back(static_cast<std::uint8_t>(
            (sample.echo ? 0x01 : 0) | (step > 0 ? 0x02 : 0)
        ));
        table.push_back(static_cast<std::uint8_t>(step & 0xFF));
        table.push_back(static_cast<std::uint8_t>((step >> 8) & 0xFF));
        table.push_back(0);
    }
    return table;
}

// Millisecond offsets land exactly on half-milliseconds for many tempos
// (for example 62.5 ms at 120 BPM and 24 PPQ). A consistent upward bias
// keeps identical bars and routines on identical timing.
constexpr double kTieBias = 1e-6;

struct PitchPatch {
    std::size_t lowOffset = 0;
    std::size_t highOffset = 0;
    int pitch = 0;
    int sampleIndex = 0;
    bool slide = false;
    // Semitones added to the note's pitch: a slide's bend and the drum octave.
    double semitones = 0.0;
};

// Appends a wait of 1..255 milliseconds: one byte for 1..127, two for longer.
void appendWait(std::vector<std::uint8_t>& out, std::int64_t milliseconds) {
    if (milliseconds <= 127) {
        out.push_back(static_cast<std::uint8_t>(
            SpcOp::ShortWait | milliseconds
        ));
        return;
    }
    out.push_back(SpcOp::Wait);
    out.push_back(static_cast<std::uint8_t>(milliseconds));
}

// Encodes events into one contiguous stream. The clock is the interpreter's
// elapsed time, so waits account for what has already been emitted.
class StreamWriter {
public:
    explicit StreamWriter(const std::vector<EncoderSample>* samples)
        : samples_(samples) {
        voiceSample_.fill(-1);
    }

    std::vector<std::uint8_t> bytes;
    std::vector<PitchPatch> patches;
    std::int64_t clock = 0;
    std::size_t noteOns = 0;

    void waitUntil(std::int64_t milliseconds) {
        std::int64_t remaining = milliseconds - clock;
        while (remaining > 0) {
            const std::int64_t chunk =
                std::min<std::int64_t>(255, remaining);
            appendWait(bytes, chunk);
            remaining -= chunk;
        }
        clock = std::max(clock, milliseconds);
    }

    // The driver's registers are no longer known at a subroutine boundary or
    // a loop target, so the next note or volume write is sent in full.
    void forget() {
        voiceSample_.fill(-1);
        volume_.fill(ChannelVolume{});
    }

    void event(
        const CompactSequenceEvent& event,
        double originMilliseconds
    ) {
        waitUntil(std::llround(
            event.milliseconds - originMilliseconds +
            kTieBias
        ));
        const int channel = std::clamp(event.channel, 0, 7);

        switch (event.op) {
            case CompactSequenceOp::NoteOff:
                if (event.value != 0) {
                    // value is the GAIN code for the release decay. The
                    // voice's ADSR must be restored by its next SetSample.
                    bytes.insert(
                        bytes.end(),
                        {
                            SpcOp::family(SpcOp::Kind::Release, channel),
                            static_cast<std::uint8_t>(event.value & 0xFF)
                        }
                    );
                    voiceSample_[channel] = -1;
                    return;
                }
                bytes.push_back(SpcOp::family(SpcOp::Kind::NoteOff, channel));
                return;
            case CompactSequenceOp::Controller:
                writeController(event, channel);
                return;
            case CompactSequenceOp::PitchSlide:
                writePitch(
                    event,
                    channel,
                    static_cast<double>(event.value) / 256.0 +
                        event.transpose,
                    true
                );
                return;
            case CompactSequenceOp::NoteOn:
                writeNoteOn(event, channel);
                return;
            case CompactSequenceOp::Wait:
            case CompactSequenceOp::Transpose:
                return;
        }
    }

    void patch(std::uint16_t address, std::uint8_t value) {
        bytes.insert(
            bytes.end(),
            {
                SpcOp::Patch,
                static_cast<std::uint8_t>(address & 0xFF),
                static_cast<std::uint8_t>(address >> 8),
                value
            }
        );
    }

private:
    [[nodiscard]] const EncoderSample* sample(int index) const {
        if (samples_ == nullptr || index < 0 ||
            static_cast<std::size_t>(index) >= samples_->size()) {
            return nullptr;
        }
        return &(*samples_)[static_cast<std::size_t>(index)];
    }

    [[nodiscard]] int pitchWordFor(
        int pitch,
        int sampleIndex,
        double semitones,
        bool slide
    ) const {
        (void)slide;
        const EncoderSample* found = sample(sampleIndex);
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

    void writePitch(
        const CompactSequenceEvent& event,
        int channel,
        double semitones,
        bool slide
    ) {
        const int word = pitchWordFor(
            event.pitch,
            static_cast<int>(event.sampleIndex),
            semitones,
            slide
        );
        bytes.insert(
            bytes.end(),
            {
                SpcOp::family(SpcOp::Kind::PitchSet, channel),
                static_cast<std::uint8_t>(word & 0xFF),
                static_cast<std::uint8_t>(word >> 8)
            }
        );
        const std::size_t lowOffset = bytes.size() - 2;
        const std::size_t highOffset = bytes.size() - 1;
        patches.push_back({
            lowOffset,
            highOffset,
            event.pitch,
            static_cast<int>(event.sampleIndex),
            slide,
            semitones
        });
    }

    void writeController(
        const CompactSequenceEvent& event,
        int channel
    ) {
        if (event.controller == kTrackerStereoController) {
            writeVolume(
                channel,
                std::clamp(event.velocityLeft, 0, 127),
                std::clamp(event.velocityRight, 0, 127)
            );
            return;
        }
        const int value = std::clamp(event.value, 0, 127);
        if (event.controller == 7) {
            writeVolume(channel, value, value);
        } else if (event.controller == 10) {
            writeVolume(channel, value, 127 - value);
        }
    }

    // Sends the channel's volume unless the registers already hold it.
    void writeVolume(int channel, int left, int right) {
        ChannelVolume& known = volume_[static_cast<std::size_t>(channel)];
        if (known.known && known.left == left && known.right == right) {
            return;
        }
        bytes.insert(bytes.end(), {
            SpcOp::family(SpcOp::Kind::VolumeSet, channel),
            static_cast<std::uint8_t>(left),
            static_cast<std::uint8_t>(right)
        });
        known = ChannelVolume{true, left, right};
    }

    void writeNoteOn(
        const CompactSequenceEvent& event,
        int channel
    ) {
        const auto base = static_cast<std::uint8_t>(channel * 0x10);
        const auto mask = static_cast<std::uint8_t>(1 << channel);
        const int index = static_cast<int>(event.sampleIndex);
        const EncoderSample* found = sample(index);
        if (voiceSample_[static_cast<std::size_t>(channel)] != index) {
            voiceSample_[static_cast<std::size_t>(channel)] = index;
            const int srcn = found != nullptr ? found->srcn : index;
            const bool noise = found != nullptr && found->hardwareNoise;
            // Samples in the driver's table load with 3 bytes. Estimates have
            // no sample data, so they assume the table as well.
            const bool inTable =
                samples_ == nullptr ||
                (found != nullptr && !noise && index < 256);
            if (inTable) {
                bytes.insert(bytes.end(), {
                    SpcOp::family(SpcOp::Kind::SetSample, channel),
                    static_cast<std::uint8_t>(index)
                });
            } else {
                bytes.insert(bytes.end(), {
                    SpcOp::SetVoice,
                    base,
                    static_cast<std::uint8_t>(srcn),
                    static_cast<std::uint8_t>(
                        found != nullptr ? found->adsr1 : 0x8F
                    ),
                    static_cast<std::uint8_t>(
                        found != nullptr ? found->adsr2 : 0xE0
                    ),
                    static_cast<std::uint8_t>(
                        found != nullptr ? found->gain : 0
                    ),
                    mask,
                    static_cast<std::uint8_t>(noise ? mask : 0)
                });
            }
        }
        const int word = pitchWordFor(
            event.pitch,
            index,
            static_cast<double>(event.transpose),
            false
        );
        const int velocity = std::clamp(event.velocity, 0, 127);
        const int left = event.velocityLeft >= 0
            ? std::clamp(event.velocityLeft, 0, 127)
            : velocity;
        const int right = event.velocityRight >= 0
            ? std::clamp(event.velocityRight, 0, 127)
            : velocity;
        const bool mono = left == right;
        // The volume registers keep the channel's last volume, so a note at
        // that volume sends no volume bytes.
        const ChannelVolume known = volume_[static_cast<std::size_t>(channel)];
        const bool sameVolume =
            known.known && known.left == left && known.right == right;
        if (sameVolume) {
            bytes.push_back(SpcOp::family(SpcOp::Kind::NoteOnSameVol, channel));
        } else if (mono) {
            bytes.push_back(SpcOp::family(SpcOp::Kind::NoteOnMono, channel));
        } else {
            bytes.push_back(SpcOp::family(SpcOp::Kind::NoteOn, channel));
        }
        const std::size_t lowOffset = bytes.size();
        bytes.push_back(static_cast<std::uint8_t>(word & 0xFF));
        const std::size_t highOffset = bytes.size();
        bytes.push_back(static_cast<std::uint8_t>(word >> 8));
        if (!sameVolume) {
            bytes.push_back(static_cast<std::uint8_t>(left));
            if (!mono) {
                bytes.push_back(static_cast<std::uint8_t>(right));
            }
            volume_[static_cast<std::size_t>(channel)] =
                ChannelVolume{true, left, right};
        }
        patches.push_back({
            lowOffset,
            highOffset,
            event.pitch,
            index,
            false,
            static_cast<double>(event.transpose)
        });
        ++noteOns;
    }

    // What the channel's volume registers hold, when known.
    struct ChannelVolume {
        bool known = false;
        int left = 0;
        int right = 0;
    };
    const std::vector<EncoderSample>* samples_;
    std::array<int, 8> voiceSample_{};
    std::array<ChannelVolume, 8> volume_{};
};

// Writes one routine as a block that ends with Return, timed so that its
// duration equals the bar it replaces.
struct EncodedRoutine {
    std::vector<std::uint8_t> bytes;
    std::vector<PitchPatch> patches;
    std::int64_t durationMilliseconds = 0;
    std::size_t noteOns = 0;
};

EncodedRoutine encodeRoutine(
    const SequenceSubroutine& routine,
    const std::vector<EncoderSample>* samples
) {
    StreamWriter writer(samples);
    for (const CompactSequenceEvent& event : routine.events) {
        writer.event(event, routine.startMilliseconds);
    }
    writer.waitUntil(std::llround(
        routine.endMilliseconds - routine.startMilliseconds +
        kTieBias
    ));
    writer.bytes.push_back(SpcOp::Return);
    EncodedRoutine encoded;
    encoded.bytes = std::move(writer.bytes);
    encoded.patches = std::move(writer.patches);
    encoded.durationMilliseconds = writer.clock;
    encoded.noteOns = writer.noteOns;
    return encoded;
}

} // namespace

SpcDriverImage encodeSpcDriver(
    const SequenceCompactionResult& compaction,
    const std::vector<EncoderSample>& samples,
    const SpcDriverParameters& parameters
) {
    SpcDriverImage image;
    const std::vector<std::uint8_t> sampleTable =
        buildSampleTable(samples, parameters.extendedSamples);
    image.codeBytes = interpreterBytes(parameters, sampleTable);

    std::vector<EncodedRoutine> routines;
    std::vector<std::uint16_t> routineAddresses;
    routines.reserve(compaction.subroutines.size());
    routineAddresses.reserve(compaction.subroutines.size());
    std::uint32_t cursor =
        static_cast<std::uint32_t>(parameters.driverAddress) +
        static_cast<std::uint32_t>(image.codeBytes);
    for (const SequenceSubroutine& routine :
         compaction.subroutines) {
        EncodedRoutine encoded =
            encodeRoutine(routine, &samples);
        routineAddresses.push_back(
            static_cast<std::uint16_t>(cursor)
        );
        cursor += static_cast<std::uint32_t>(
            encoded.bytes.size()
        );
        routines.push_back(std::move(encoded));
    }

    const auto mainAddress =
        static_cast<std::uint16_t>(cursor);
    StreamWriter main(&samples);
    std::map<int, std::size_t> pitchCounts;
    const auto writePatches = [&](
        const EncodedRoutine& routine,
        std::uint16_t address,
        int transpose
    ) {
        for (const PitchPatch& point : routine.patches) {
            const double semitones =
                transpose + point.semitones;
            const EncoderSample* found =
                point.sampleIndex >= 0 &&
                static_cast<std::size_t>(point.sampleIndex) <
                    samples.size()
                    ? &samples[static_cast<std::size_t>(
                          point.sampleIndex
                      )]
                    : nullptr;
            const int word =
                found == nullptr
                    ? 0
                    : brrPitchWord(
                          found->pitchSource,
                          point.pitch,
                          semitones,
                          found->fixedPercussionPitch
                      );
            main.patch(
                static_cast<std::uint16_t>(
                    address + point.lowOffset
                ),
                static_cast<std::uint8_t>(word & 0xFF)
            );
            main.patch(
                static_cast<std::uint16_t>(
                    address + point.highOffset
                ),
                static_cast<std::uint8_t>(word >> 8)
            );
        }
    };

    // Loop target: the first bar that starts at or after the loop start. The
    // wait to its start is emitted first and the address is taken after it, so
    // a jump lands on the bar's events with no extra wait.
    const auto barStartMilliseconds = [](const SequenceBar& bar) {
        return bar.events.empty()
            ? std::llround(bar.startMilliseconds)
            : std::llround(
                  bar.events.front().milliseconds + kTieBias
              );
    };
    const std::int64_t loopStartMilliseconds =
        std::llround(parameters.loop.startMilliseconds);
    bool loopFound = false;
    std::int64_t loopTargetMilliseconds = 0;
    std::size_t loopOffset = 0;

    for (const SequenceBar& bar : compaction.mainBars) {
        if (parameters.loop.enabled && !loopFound &&
            barStartMilliseconds(bar) >= loopStartMilliseconds) {
            loopFound = true;
            loopTargetMilliseconds = barStartMilliseconds(bar);
            main.forget();
            main.waitUntil(loopTargetMilliseconds);
            loopOffset = main.bytes.size();
        }
        const bool call =
            bar.events.empty() &&
            bar.signature < routines.size();
        if (!call) {
            for (const CompactSequenceEvent& event :
                 bar.events) {
                main.event(event, 0.0);
                if (event.op == CompactSequenceOp::NoteOn) {
                    ++pitchCounts[event.pitch];
                }
            }
            continue;
        }
        const EncodedRoutine& routine =
            routines[bar.signature];
        main.waitUntil(
            std::llround(bar.startMilliseconds)
        );
        if (bar.transpose != 0 &&
            !routine.patches.empty()) {
            writePatches(
                routine,
                routineAddresses[bar.signature],
                bar.transpose
            );
        }
        main.bytes.insert(main.bytes.end(), {
            SpcOp::Call,
            static_cast<std::uint8_t>(
                routineAddresses[bar.signature] & 0xFF
            ),
            static_cast<std::uint8_t>(
                routineAddresses[bar.signature] >> 8
            )
        });
        main.clock += routine.durationMilliseconds;
        main.forget();
        main.noteOns += routine.noteOns;
    }
    for (const SequenceBar& bar : compaction.mainBars) {
        if (bar.events.empty() &&
            bar.signature < routines.size()) {
            for (const CompactSequenceEvent& event :
                 compaction.subroutines[bar.signature].events) {
                if (event.op == CompactSequenceOp::NoteOn) {
                    ++pitchCounts[event.pitch + bar.transpose];
                }
            }
        }
    }
    if (loopFound) {
        // The song ends at durationMilliseconds. The window repeats, so the
        // jump is taken after the rest of the window: the target comes
        // (targetMs - loopStart) after the end, as it does in the first pass
        // after the window's start.
        main.waitUntil(std::llround(parameters.loop.durationMilliseconds));
        std::int64_t pending =
            loopTargetMilliseconds - loopStartMilliseconds;
        while (pending > 0) {
            const std::int64_t chunk = std::min<std::int64_t>(255, pending);
            appendWait(main.bytes, chunk);
            pending -= chunk;
        }
        const auto target = static_cast<std::uint16_t>(
            mainAddress + loopOffset
        );
        main.bytes.insert(main.bytes.end(), {
            SpcOp::Jump,
            static_cast<std::uint8_t>(target & 0xFF),
            static_cast<std::uint8_t>(target >> 8)
        });
    } else {
        main.bytes.push_back(SpcOp::End);
    }

    std::vector<std::uint8_t> code =
        assembleInterpreter(parameters, mainAddress, sampleTable);
    image.bytes = std::move(code);
    for (const EncodedRoutine& routine : routines) {
        image.bytes.insert(
            image.bytes.end(),
            routine.bytes.begin(),
            routine.bytes.end()
        );
    }
    image.bytes.insert(
        image.bytes.end(),
        main.bytes.begin(),
        main.bytes.end()
    );
    image.sequenceBytes =
        image.bytes.size() - image.codeBytes;
    image.emittedNoteOnCount = main.noteOns;
    image.emittedPitchCounts = std::move(pitchCounts);
    return image;
}

std::size_t estimateSequenceBlockBytes(
    const std::vector<CompactSequenceEvent>& events,
    double originMilliseconds,
    double endMilliseconds
) {
    StreamWriter writer(nullptr);
    for (const CompactSequenceEvent& event : events) {
        writer.event(event, originMilliseconds);
    }
    if (std::isfinite(endMilliseconds)) {
        writer.waitUntil(std::llround(
            endMilliseconds - originMilliseconds + kTieBias
        ));
    }
    return writer.bytes.size();
}

} // namespace midi2spc
