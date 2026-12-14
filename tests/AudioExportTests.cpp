#include "midi2spc/AudioExport.h"
#include "midi2spc/OriginalRender.h"

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>
#include <vector>

namespace {

namespace audio = midi2spc::audio;

std::filesystem::path tempPath(const std::string& name) {
    return std::filesystem::temp_directory_path() / ("midi2spc_test_" + name);
}

std::vector<char> readAll(const std::filesystem::path& path) {
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

std::uint32_t littleU32(const std::vector<char>& bytes, std::size_t offset) {
    return static_cast<std::uint8_t>(bytes[offset]) |
           (static_cast<std::uint8_t>(bytes[offset + 1]) << 8) |
           (static_cast<std::uint8_t>(bytes[offset + 2]) << 16) |
           (static_cast<std::uint32_t>(static_cast<std::uint8_t>(bytes[offset + 3])) << 24);
}

// A ProTracker module with one pattern: a looping 16-frame square wave on a
// C-2 note in channel 1, with the song's speed at libxmp's default of 6.
std::vector<char> tinyProTrackerModule() {
    std::vector<char> mod(1084 + 1024 + 32, 0);
    // Sample 1: 16 words (32 bytes), volume 64, looping the whole sample.
    const std::size_t sample = 20;
    mod[sample + 22] = 0;
    mod[sample + 23] = 16;
    mod[sample + 25] = 64;
    mod[sample + 26] = 0;
    mod[sample + 27] = 0;
    mod[sample + 28] = 0;
    mod[sample + 29] = 1;
    mod[950] = 1;     // song length: one pattern
    mod[951] = 127;   // restart position
    mod[952] = 0;     // order 0 plays pattern 0
    mod[1080] = 'M';
    mod[1081] = '.';
    mod[1082] = 'K';
    mod[1083] = '.';
    // Row 0, channel 0: period 428 (C-2), sample 1.
    mod[1084] = 0x01;
    mod[1085] = static_cast<char>(0xAC);
    mod[1086] = 0x10;
    mod[1087] = 0x00;
    // Sample data: 16 frames at +100 then 16 at -100, a square wave.
    for (int index = 0; index < 32; ++index) {
        mod[1084 + 1024 + index] = index < 16 ? 100 : -100;
    }
    return mod;
}

} // namespace

TEST_CASE("A WAV export is 16-bit stereo at the requested rate", "[audio][export]") {
    const std::vector<std::int16_t> stereo = {0, 0, 1000, -1000, -2000, 2000};
    const auto path = tempPath("export.wav");
    audio::writeWav(path.string(), stereo, 32000);

    const std::vector<char> bytes = readAll(path);
    std::filesystem::remove(path);
    REQUIRE(bytes.size() == 44 + stereo.size() * 2);
    CHECK(std::string(bytes.data(), 4) == "RIFF");
    CHECK(std::string(bytes.data() + 8, 4) == "WAVE");
    CHECK(littleU32(bytes, 24) == 32000);
    CHECK(littleU32(bytes, 40) == stereo.size() * 2);
    CHECK(static_cast<std::uint8_t>(bytes[44 + 4]) == 0xE8);  // 1000, little-endian
    CHECK(static_cast<std::uint8_t>(bytes[44 + 5]) == 0x03);
}

TEST_CASE("An MP3 export is a constant 256 kbps stereo stream", "[audio][export]") {
    if (!audio::mp3EncoderAvailable()) {
        SKIP("This build has no LAME encoder");
    }
    // One second of a 440 Hz tone.
    std::vector<std::int16_t> stereo;
    for (int frame = 0; frame < 32000; ++frame) {
        const auto value = static_cast<std::int16_t>(
            8000.0 * std::sin(2.0 * 3.14159265358979 * 440.0 * frame / 32000.0));
        stereo.push_back(value);
        stereo.push_back(value);
    }
    const auto path = tempPath("export.mp3");
    audio::writeMp3(path.string(), stereo, 32000, 256);

    const std::vector<char> bytes = readAll(path);
    std::filesystem::remove(path);
    REQUIRE(bytes.size() > 2);
    // A file starts with an ID3 tag or an MPEG frame sync (0xFF 0xE0+).
    const bool tagged = std::string(bytes.data(), 3) == "ID3";
    const bool synced = static_cast<std::uint8_t>(bytes[0]) == 0xFF &&
                        (static_cast<std::uint8_t>(bytes[1]) & 0xE0) == 0xE0;
    CHECK((tagged || synced));
    // 256 kbps for one second is 32 000 bytes. LAME's frame padding and encoder
    // delay add a little on top, so allow 10%.
    CHECK(static_cast<double>(bytes.size()) == Catch::Approx(32000.0).epsilon(0.10));
}

TEST_CASE("The original module renders once through libxmp to its loop point", "[audio][original]") {
    const auto path = tempPath("square.mod");
    const std::vector<char> mod = tinyProTrackerModule();
    {
        std::ofstream out(path, std::ios::binary);
        out.write(mod.data(), static_cast<std::streamsize>(mod.size()));
    }
    const std::vector<std::int16_t> pcm = midi2spc::renderTrackerOriginal(path.string(), 32000);
    std::filesystem::remove(path);

    // One pattern of 64 rows at speed 6 and 125 BPM is 64 * 6 * 20 ms = 7.68 s.
    const double seconds = static_cast<double>(pcm.size()) / 2.0 / 32000.0;
    CHECK(seconds == Catch::Approx(7.68).margin(0.1));
    int peak = 0;
    for (const std::int16_t sample : pcm) {
        peak = std::max(peak, std::abs(static_cast<int>(sample)));
    }
    CHECK(peak > 1000);
}
