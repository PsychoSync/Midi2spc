#include "midi2spc/AudioExport.h"

#include <algorithm>
#include <cstring>
#include <fstream>
#include <stdexcept>

#if MIDI2SPC_HAS_LAME
#include <lame/lame.h>
#endif

namespace midi2spc::audio {
namespace {

void putU32(std::vector<char>& out, std::uint32_t value) {
    for (int shift = 0; shift < 32; shift += 8) {
        out.push_back(static_cast<char>((value >> shift) & 0xFF));
    }
}

void putU16(std::vector<char>& out, std::uint16_t value) {
    out.push_back(static_cast<char>(value & 0xFF));
    out.push_back(static_cast<char>((value >> 8) & 0xFF));
}

void writeBytes(const std::string& path, const std::vector<char>& bytes) {
    std::ofstream out(path, std::ios::binary);
    if (!out) {
        throw std::runtime_error("Unable to write " + path);
    }
    out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
    if (!out) {
        throw std::runtime_error("Write failed for " + path);
    }
}

} // namespace

bool mp3EncoderAvailable() {
#if MIDI2SPC_HAS_LAME
    return true;
#else
    return false;
#endif
}

void writeWav(
    const std::string& path,
    const std::vector<std::int16_t>& stereo,
    int sampleRate
) {
    const std::uint32_t dataBytes =
        static_cast<std::uint32_t>(stereo.size() * sizeof(std::int16_t));
    std::vector<char> out;
    out.reserve(44 + dataBytes);
    out.insert(out.end(), {'R', 'I', 'F', 'F'});
    putU32(out, 36 + dataBytes);
    out.insert(out.end(), {'W', 'A', 'V', 'E', 'f', 'm', 't', ' '});
    putU32(out, 16);
    putU16(out, 1);  // PCM
    putU16(out, 2);  // stereo
    putU32(out, static_cast<std::uint32_t>(sampleRate));
    putU32(out, static_cast<std::uint32_t>(sampleRate) * 4);
    putU16(out, 4);   // block align
    putU16(out, 16);  // bits per sample
    out.insert(out.end(), {'d', 'a', 't', 'a'});
    putU32(out, dataBytes);
    for (const std::int16_t sample : stereo) {
        putU16(out, static_cast<std::uint16_t>(sample));
    }
    writeBytes(path, out);
}

void writeMp3(
    const std::string& path,
    const std::vector<std::int16_t>& stereo,
    int sampleRate,
    int kilobitsPerSecond
) {
#if MIDI2SPC_HAS_LAME
    lame_t encoder = lame_init();
    if (encoder == nullptr) {
        throw std::runtime_error("Unable to start the MP3 encoder");
    }
    lame_set_num_channels(encoder, 2);
    lame_set_in_samplerate(encoder, sampleRate);
    lame_set_out_samplerate(encoder, sampleRate);
    lame_set_mode(encoder, STEREO);
    lame_set_brate(encoder, kilobitsPerSecond);
    lame_set_VBR(encoder, vbr_off);
    lame_set_quality(encoder, 2);
    if (lame_init_params(encoder) < 0) {
        lame_close(encoder);
        throw std::runtime_error("The MP3 encoder rejected its settings");
    }

    const std::size_t frames = stereo.size() / 2;
    constexpr std::size_t kChunkFrames = 4096;
    std::vector<unsigned char> mp3;
    std::vector<unsigned char> buffer(
        static_cast<std::size_t>(1.25 * kChunkFrames + 7200)
    );
    std::vector<char> out;
    for (std::size_t start = 0; start < frames; start += kChunkFrames) {
        const std::size_t count = std::min(kChunkFrames, frames - start);
        const int written = lame_encode_buffer_interleaved(
            encoder,
            const_cast<std::int16_t*>(stereo.data() + 2 * start),
            static_cast<int>(count),
            buffer.data(),
            static_cast<int>(buffer.size())
        );
        if (written < 0) {
            lame_close(encoder);
            throw std::runtime_error("MP3 encoding failed");
        }
        out.insert(out.end(), buffer.begin(), buffer.begin() + written);
    }
    const int tail = lame_encode_flush(
        encoder,
        buffer.data(),
        static_cast<int>(buffer.size())
    );
    if (tail > 0) {
        out.insert(out.end(), buffer.begin(), buffer.begin() + tail);
    }
    lame_close(encoder);
    writeBytes(path, out);
#else
    (void)path;
    (void)stereo;
    (void)sampleRate;
    (void)kilobitsPerSecond;
    throw std::runtime_error(
        "MP3 export needs the LAME encoder. Install it with: brew install lame"
    );
#endif
}

} // namespace midi2spc::audio
