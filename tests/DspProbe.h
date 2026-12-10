#pragma once

#include "spc.h"

#include <array>
#include <cstdint>
#include <stdexcept>
#include <vector>

namespace midi2spc::test {

// Register state after one millisecond of playback.
struct DspFrame {
    // Envelope level (ENVX) of each voice. Onsets and releases show up as
    // rises and falls here, whatever the sample contains.
    std::array<std::uint8_t, 8> envelope{};
    // NON register: bit n set when voice n plays the noise generator.
    std::uint8_t noiseEnable = 0;
};

// Runs an SPC image one millisecond at a time and records the S-DSP state
// after each millisecond.
class DspEnvelopeProbe {
public:
    using Frame = DspFrame;

    static std::vector<Frame> run(
        const std::vector<std::uint8_t>& spcImage,
        int milliseconds
    ) {
        SNES_SPC* emulator = spc_new();
        if (emulator == nullptr) {
            throw std::runtime_error("Unable to allocate emulator");
        }
        const char* loadError = spc_load_spc(
            emulator,
            spcImage.data(),
            static_cast<long>(spcImage.size())
        );
        if (loadError != nullptr) {
            spc_delete(emulator);
            throw std::runtime_error(loadError);
        }
        spc_clear_echo(emulator);

        // 32 kHz stereo: 64 shorts per millisecond.
        std::array<short, 64> pcm{};
        std::vector<std::uint8_t> state(66'048);
        std::vector<Frame> frames;
        frames.reserve(static_cast<std::size_t>(milliseconds));
        for (int millisecond = 0; millisecond < milliseconds; ++millisecond) {
            spc_play(emulator, static_cast<int>(pcm.size()), pcm.data());
            spc_save_spc(emulator, state.data());
            Frame frame{};
            for (std::size_t voice = 0; voice < frame.envelope.size(); ++voice) {
                frame.envelope[voice] =
                    state[dspOffset + voice * 0x10 + 0x08];
            }
            frame.noiseEnable = state[dspOffset + 0x3D];
            frames.push_back(frame);
        }
        spc_delete(emulator);
        return frames;
    }

    // First millisecond at or after `from` where `voice` rises from silence
    // to a clear attack, or -1 if it never does before `until`.
    static int attackAfter(
        const std::vector<Frame>& frames,
        int voice,
        int from,
        int until
    ) {
        for (int millisecond = from < 1 ? 1 : from;
             millisecond < until &&
             millisecond < static_cast<int>(frames.size());
             ++millisecond) {
            const int now = frames[millisecond].envelope[voice];
            const int before = frames[millisecond - 1].envelope[voice];
            if (now >= 0x40 && before < 0x10) {
                return millisecond;
            }
        }
        return -1;
    }

private:
    // Offset of the DSP register block in an SPC file (snes_spc layout).
    static constexpr std::size_t dspOffset = 0x10100;
};

} // namespace midi2spc::test
