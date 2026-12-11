#pragma once

#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

namespace midi2spc::spc_asm {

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

} // namespace midi2spc::spc_asm
