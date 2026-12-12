#include "midi2spc/BrrCodec.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <fstream>
#include <filesystem>
#include <limits>
#include <numbers>
#include <regex>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unordered_set>
#include <vector>

namespace midi2spc {
namespace {

std::uint16_t readU16(std::istream& stream) {
    std::uint8_t bytes[2]{};
    stream.read(reinterpret_cast<char*>(bytes), 2);
    return static_cast<std::uint16_t>(bytes[0]) |
           static_cast<std::uint16_t>(bytes[1] << 8);
}

std::uint32_t readU32(std::istream& stream) {
    std::uint8_t bytes[4]{};
    stream.read(reinterpret_cast<char*>(bytes), 4);
    return static_cast<std::uint32_t>(bytes[0]) |
           (static_cast<std::uint32_t>(bytes[1]) << 8) |
           (static_cast<std::uint32_t>(bytes[2]) << 16) |
           (static_cast<std::uint32_t>(bytes[3]) << 24);
}

int clampNibble(int value) {
    return std::clamp(value, -8, 7);
}

int parseHexByte(const std::string& text) {
    return static_cast<int>(std::stoul(text, nullptr, 16)) & 0xFF;
}

std::string normalizedKey(std::string path) {
    std::transform(
        path.begin(),
        path.end(),
        path.begin(),
        [](unsigned char character) {
            return static_cast<char>(std::tolower(character));
        }
    );
    return path;
}

int inferRootPitch(const std::string& displayName) {
    static const std::regex notePattern(
        R"((^|[^A-Za-z])C([1-7])([^0-9]|$))"
    );
    std::smatch match;
    if (std::regex_search(
            displayName,
            match,
            notePattern
        )) {
        return 12 * (std::stoi(match[2].str()) + 1);
    }
    return 60;
}

int rootPitchFromFileName(const std::string& fileName) {
    static const std::regex rootPattern(R"(-root(\d{1,3})\.brr$)");
    std::smatch match;
    if (std::regex_search(fileName, match, rootPattern)) {
        const int key = std::stoi(match[1].str());
        if (key >= 0 && key <= 127) {
            return key;
        }
    }
    return inferRootPitch(fileName);
}

std::string lowerText(std::string value) {
        std::transform(
            value.begin(),
            value.end(),
            value.begin(),
            [](unsigned char character) {
                return static_cast<char>(
                    std::tolower(character)
                );
}
        );
        return value;
    }

std::vector<std::string> tokensOf(
        const std::string& value
) {
        std::vector<std::string> result;
        std::string token;
        for (const unsigned char character : value) {
            if (std::isalnum(character)) {
                token.push_back(
                    static_cast<char>(
                        std::tolower(character)
                    )
                );
            } else if (!token.empty()) {
                if (token.size() >= 3) {
                    result.push_back(token);
                }
                token.clear();
            }
        }
        if (token.size() >= 3) {
            result.push_back(token);
        }
    return result;
}

std::string preferredCategory(
        const std::string& instrumentName,
        int gmProgram
) {
        const std::string name =
            lowerText(instrumentName);
        const bool acoustic =
            name.find("acoustic") !=
            std::string::npos;
        if (name.find("vocal") != std::string::npos ||
            name.find("voice") != std::string::npos ||
            name.find("choir") != std::string::npos) {
            return "Vocal";
        }
        if (name.find("organ") != std::string::npos ||
            name.find("hammond") != std::string::npos ||
            name.find("accord") != std::string::npos) {
            return "Organ";
        }
        if (name.find("bass") != std::string::npos) {
            return "Bass";
        }
        if (name.find("guitar") != std::string::npos ||
            name.find("mandolin") != std::string::npos ||
            name.find("ukulele") != std::string::npos) {
            return "Guitar";
        }
        if (name.find("piano") != std::string::npos ||
            name.find("clav") != std::string::npos ||
            name.find("harpsichord") !=
                std::string::npos) {
            return "Keys";
        }
        if (name.find("marimba") != std::string::npos ||
            name.find("xyl") != std::string::npos ||
            name.find("vibraphone") !=
                std::string::npos ||
            name.find("bell") != std::string::npos ||
            name.find("celesta") != std::string::npos ||
            name.find("music box") !=
                std::string::npos) {
            return "Mallet";
        }
        if (name.find("trumpet") != std::string::npos ||
            name.find("trombone") != std::string::npos ||
            name.find("horn") != std::string::npos ||
            name.find("tuba") != std::string::npos ||
            name.find("brass") != std::string::npos) {
            return "Horn";
        }
        if (name.find("flute") != std::string::npos ||
            name.find("oboe") != std::string::npos ||
            name.find("clarinet") != std::string::npos ||
            name.find("sax") != std::string::npos ||
            name.find("recorder") != std::string::npos ||
            name.find("pan flute") !=
                std::string::npos) {
            return "Air";
        }
        if (name.find("string") != std::string::npos ||
            name.find("mellotron") !=
                std::string::npos ||
            name.find("violin") != std::string::npos ||
            name.find("viola") != std::string::npos ||
            name.find("cello") != std::string::npos ||
            name.find("orches") != std::string::npos) {
            return "Ensemble";
        }
        if (name.find("pad") != std::string::npos ||
            name.find("sweep") != std::string::npos ||
            name.find("polysynth") !=
                std::string::npos) {
            return "Synth Pad";
        }
        if (name.find("synth") != std::string::npos ||
            name.find("lead") != std::string::npos) {
            return "Synth Lead";
        }
        if (acoustic) {
            return "Guitar";
        }

        const int family =
            std::clamp(gmProgram, 0, 127) / 8;
        constexpr const char* categories[16] = {
            "Keys",
            "Mallet",
            "Organ",
            "Guitar",
            "Bass",
            "Ensemble",
            "Ensemble",
            "Horn",
            "Air",
            "Air",
            "Synth Lead",
            "Synth Pad",
            "Synth Variation",
            "World",
            "Drum Kit",
            "Sound Effects"
        };
        return categories[
            static_cast<std::size_t>(
                family
            )
        ];
}

} // namespace

void SampleBank::loadAddmusicKPack(
    const std::filesystem::path& root
) {
    namespace fs = std::filesystem;
    if (!fs::exists(root) || !fs::is_directory(root)) {
        throw std::runtime_error(
            "AddmusicK sample pack not found: " +
            root.string()
        );
    }

    struct PatternParameters {
        int adsr1 = 0;
        int adsr2 = 0;
        int gain = 0x7F;
        int tuning = 0x10;
        int subtuning = 0;
    };
    std::map<std::string, PatternParameters> parameters;

    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file() ||
            entry.path().filename() != "!patterns.txt") {
            continue;
        }

        std::ifstream stream(entry.path());
        std::string line;
        while (std::getline(stream, line)) {
            const std::size_t comment = line.find(';');
            if (comment != std::string::npos) {
                line.erase(comment);
            }
            const std::size_t firstQuote = line.find('"');
            const std::size_t lastQuote = line.rfind('"');
            if (firstQuote == std::string::npos ||
                lastQuote <= firstQuote) {
                continue;
            }

            const std::string filename =
                line.substr(
                    firstQuote + 1,
                    lastQuote - firstQuote - 1
                );
            std::vector<int> values;
            for (std::size_t position = lastQuote + 1;
                 position < line.size() &&
                 values.size() < 5;) {
                const std::size_t dollar =
                    line.find('$', position);
                if (dollar == std::string::npos) {
                    break;
                }
                std::size_t end = dollar + 1;
                while (end < line.size() &&
                       std::isxdigit(
                           static_cast<unsigned char>(
                               line[end]
                           )
                       )) {
                    ++end;
                }
                if (end > dollar + 1) {
                    values.push_back(
                        parseHexByte(
                            line.substr(
                                dollar + 1,
                                end - dollar - 1
                            )
                        )
                    );
                }
                position = end;
            }
            if (values.empty()) {
                continue;
            }
            while (values.size() < 5) {
                values.push_back(0);
            }
            const fs::path relative =
                fs::relative(
                    entry.path().parent_path() /
                        filename,
                    root
                );
            parameters.emplace(
                normalizedKey(relative.generic_string()),
                PatternParameters{
                    values[0],
                    values[1],
                    values[2],
                    values[3],
                    values[4]
                }
            );
        }
    }

    addmusicKSamples_.clear();
    addmusicKCatalog_.clear();
    for (const fs::directory_entry& entry :
         fs::recursive_directory_iterator(root)) {
        if (!entry.is_regular_file() ||
            entry.path().extension() != ".brr") {
            continue;
        }

        const std::string relative =
            fs::relative(entry.path(), root)
                .generic_string();
        const std::string key = normalizedKey(relative);
        const PatternParameters sampleParameters =
            parameters.contains(key)
                ? parameters.at(key)
                : PatternParameters{};

        BrrSample sample = readBrrFile(entry.path());
        sample.adsr1 = sampleParameters.adsr1;
        sample.adsr2 = sampleParameters.adsr2;
        sample.gain = sampleParameters.gain;
        sample.tuning = sampleParameters.tuning;
        sample.subtuning = sampleParameters.subtuning;
        addmusicKSamples_.emplace(
            key,
            sample
        );

        AddmusicKSampleInfo info;
        info.relativePath = relative;
        info.displayName =
            entry.path().stem().string();
        info.byteCount = sample.bytes.size();
        info.rootPitch = sample.basePitch;
        info.loopStartBlock = sample.loopStartBlock;
        fs::path categoryPath =
            fs::relative(entry.path(), root)
                .parent_path();
        for (const fs::path& component :
             categoryPath) {
            if (!component.empty() &&
                component != ".") {
                info.categories.push_back(
                    component.string()
                );
            }
        }
        addmusicKCatalog_.push_back(std::move(info));
    }

    std::sort(
        addmusicKCatalog_.begin(),
        addmusicKCatalog_.end(),
        [](const AddmusicKSampleInfo& left,
           const AddmusicKSampleInfo& right) {
            if (left.categories != right.categories) {
                return left.categories <
                       right.categories;
            }
            return left.displayName <
                   right.displayName;
        }
    );
}

BrrSample readBrrFile(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    std::vector<std::uint8_t> fileBytes(
        static_cast<std::size_t>(
            std::filesystem::file_size(path)
        )
    );
    stream.read(
        reinterpret_cast<char*>(fileBytes.data()),
        static_cast<std::streamsize>(fileBytes.size())
    );
    if (!stream || fileBytes.size() < 11 ||
        (fileBytes.size() - 2) % 9 != 0) {
        throw std::runtime_error(
            "Invalid AddmusicK BRR sample: " +
            path.string()
        );
    }

    const std::uint16_t loopOffset =
        static_cast<std::uint16_t>(fileBytes[0]) |
        static_cast<std::uint16_t>(
            fileBytes[1] << 8
        );
    const std::size_t blockCount =
        (fileBytes.size() - 2) / 9;
    if (loopOffset != 0xFFFF && (loopOffset % 9 != 0 ||
        loopOffset >
            blockCount * 9)) {
        throw std::runtime_error(
            "Invalid AddmusicK BRR loop offset: " +
            path.string()
        );
    }

    BrrSample sample;
    sample.sampleRate = 32'000;
    sample.basePitch = rootPitchFromFileName(
        path.filename().string()
    );
    sample.loopStartBlock =
        loopOffset == 0xFFFF ? 0 : static_cast<int>(loopOffset / 9);
    sample.bytes.assign(
        fileBytes.begin() + 2,
        fileBytes.end()
    );
    return sample;
}

std::optional<BrrSample> SampleBank::addmusicKSample(
    const std::string& relativePath
) const {
    const auto found =
        addmusicKSamples_.find(
            normalizedKey(relativePath)
        );
    if (found != addmusicKSamples_.end()) {
        return found->second;
    }
    // Samples edited in BRRPreview are referenced by absolute path.
    const std::filesystem::path path(relativePath);
    if (path.is_absolute() && std::filesystem::is_regular_file(path)) {
        BrrSample sample = readBrrFile(path);
        sample.pitchPercussionFromRoot = true;
        return sample;
    }
    return std::nullopt;
}

const std::vector<AddmusicKSampleInfo>&
SampleBank::addmusicKCatalog() const noexcept {
    return addmusicKCatalog_;
}

std::optional<std::string>
SampleBank::octaveVariant(
    const std::string& relativePath,
    int midiPitch
) const {
    const std::filesystem::path path(
        relativePath
    );
    const std::string stem =
        path.stem().string();
    static const std::regex octavePattern(
        R"(^(.*?)[ _-]?C([1-7])$)",
        std::regex::icase
    );
    std::smatch match;
    if (!std::regex_match(
            stem,
            match,
            octavePattern
        )) {
        return relativePath;
    }

    const int requestedOctave =
        std::clamp(midiPitch / 12 - 1, 1, 7);
    const std::string prefix =
        match[1].str();
    const std::filesystem::path parent =
        path.parent_path();
    const auto existsForOctave =
        [&](int octave) {
            for (const AddmusicKSampleInfo& sample :
                 addmusicKCatalog_) {
                const std::filesystem::path candidate(
                    sample.relativePath
                );
                if (candidate.parent_path() !=
                    parent ||
                    candidate.extension() !=
                        path.extension()) {
                    continue;
                }
                std::smatch candidateMatch;
                const std::string candidateStem =
                    candidate.stem().string();
                if (std::regex_match(
                        candidateStem,
                        candidateMatch,
                        octavePattern
                    ) &&
                    candidateMatch[1].str() ==
                        prefix &&
                    std::stoi(
                        candidateMatch[2].str()
                    ) == octave) {
                    return std::optional<std::string>(
                        sample.relativePath
                    );
                }
            }
            return std::optional<std::string>{};
        };
    if (auto exact =
            existsForOctave(requestedOctave);
        exact.has_value()) {
        return exact;
    }
    for (int distance = 1; distance <= 6;
         ++distance) {
        if (requestedOctave - distance >= 1) {
            if (auto lower =
                    existsForOctave(
                        requestedOctave -
                        distance
                    );
                lower.has_value()) {
                return lower;
            }
        }
        if (requestedOctave + distance <= 7) {
            if (auto upper =
                    existsForOctave(
                        requestedOctave +
                        distance
                    );
                upper.has_value()) {
                return upper;
            }
        }
    }
    return relativePath;
}

std::optional<std::string>
SampleBank::bestAddmusicKMatch(
    const std::string& instrumentName,
    int gmProgram,
    int preferredPitch
) const {
    if (addmusicKCatalog_.empty()) {
        return std::nullopt;
    }
    const std::string category =
        preferredCategory(
            instrumentName,
            gmProgram
        );
    const std::vector<std::string>
        requestTokenList =
            tokensOf(instrumentName);
    const std::unordered_set<std::string>
        requestTokens(
            requestTokenList.begin(),
            requestTokenList.end()
        );
    int bestScore =
        std::numeric_limits<int>::min();
    const AddmusicKSampleInfo* best = nullptr;
    for (const AddmusicKSampleInfo& sample :
         addmusicKCatalog_) {
        int score = 0;
        const std::string categories =
            [&] {
                std::string joined;
                for (const std::string& entry :
                     sample.categories) {
                    joined += entry + "/";
                }
                return lowerText(joined);
            }();
        if (!sample.categories.empty() &&
            sample.categories.front() ==
                category) {
            score += 10'000;
        } else if (
            categories.find(
                lowerText(category)
            ) != std::string::npos
        ) {
            score += 7'500;
        }
        const std::string display =
            lowerText(sample.displayName);
        for (const std::string& token :
             requestTokens) {
            if (token == "acoustic" ||
                token == "electric") {
                score +=
                    display.find(token) !=
                            std::string::npos
                        ? 1'200
                        : 0;
            } else if (
                display.find(token) !=
                std::string::npos
            ) {
                score += 500;
            }
        }
        score -= std::min(
            1'000,
            std::abs(
                sample.rootPitch -
                std::clamp(
                    preferredPitch,
                    24,
                    96
                )
            ) * 15
        );
        score -= static_cast<int>(
            sample.byteCount / 64
        );
        if (score > bestScore) {
            bestScore = score;
            best = &sample;
        }
    }
    return best == nullptr
        ? std::nullopt
        : std::optional<std::string>(
              best->relativePath
          );
}

std::optional<std::string>
SampleBank::bestDrumSample(
    int midiNote,
    const std::string& drumName
) const {
    static const std::map<int, std::string>
        preferredPaths = {
            {35, "Drum Kit/Acoustic/Kick Hand.brr"},
            {36, "Drum Kit/Acoustic/Kick Dry.brr"},
            {37, "Drum Kit/Acoustic/Stick 1.brr"},
            {38, "Drum Kit/Acoustic/Snare 1.brr"},
            {39, "Drum Kit/Acoustic/Clap Good.brr"},
            {40, "Drum Kit/Electric/Snare 2.brr"},
            {41, "Drum Kit/Acoustic/Tom Hollow.brr"},
            {42, "Drum Kit/Acoustic/Hat Closed Classic.brr"},
            {43, "Drum Kit/Acoustic/Tom Hall.brr"},
            {44, "Drum Kit/Acoustic/Hat Pedal.brr"},
            {45, "Drum Kit/Acoustic/Tom Wood.brr"},
            {46, "Drum Kit/Acoustic/Hat Open 1.brr"},
            {47, "Drum Kit/Acoustic/Tom Heavy.brr"},
            {48, "Drum Kit/Acoustic/Tom Hall.brr"},
            {49, "Drum Kit/Acoustic/Crash Cymbal Rock.brr"},
            {50, "Drum Kit/Acoustic/Tom Heavy.brr"},
            {51, "Drum Kit/Acoustic/Ride Standard.brr"},
            {52, "Drum Kit/Electric/Crash Cymbal Standard.brr"},
            {53, "Drum Kit/Acoustic/Ride Bell.brr"},
            {54, "Drum Kit/Percussion/Tambourine 1.brr"},
            {55, "Drum Kit/Acoustic/Splash Cymbal.brr"},
            {56, "Drum Kit/Electric/Cowbell Electric.brr"},
            {57, "Drum Kit/Acoustic/Crash Cymbal Hall.brr"},
            {58, "Drum Kit/Percussion/Vibraslap.brr"},
            {59, "Drum Kit/Acoustic/Ride Jazz.brr"},
            {60, "Drum Kit/Percussion/Conga Open.brr"},
            {61, "Drum Kit/Percussion/Conga Open.brr"},
            {62, "Drum Kit/Percussion/Conga Mute.brr"},
            {63, "Drum Kit/Percussion/Conga Open.brr"},
            {64, "Drum Kit/Percussion/Conga Open.brr"},
            {67, "Drum Kit/Percussion/Agogo C5.brr"},
            {68, "Drum Kit/Percussion/Agogo C4.brr"},
            {69, "Drum Kit/Percussion/Cabasa.brr"},
            {70, "Drum Kit/Percussion/Maracas.brr"},
            {71, "Drum Kit/Percussion/Whistle Long.brr"},
            {72, "Drum Kit/Percussion/Whistle Long.brr"},
            {75, "Drum Kit/Acoustic/Clave Default.brr"},
            {76, "Drum Kit/Percussion/Woodblock.brr"},
            {77, "Drum Kit/Percussion/Woodblock.brr"},
            {78, "Drum Kit/Percussion/Cuica Low.brr"},
            {79, "Drum Kit/Percussion/Cuica High.brr"},
            {80, "Drum Kit/Percussion/Triangle Open.brr"},
            {81, "Drum Kit/Percussion/Triangle Open.brr"},
            {82, "Drum Kit/Percussion/Shaker 1.brr"},
            {83, "Drum Kit/Percussion/Sleigh Bells.brr"},
            {85, "Drum Kit/Percussion/Castanet Solo.brr"}
        };
    const auto preferred =
        preferredPaths.find(midiNote);
    if (preferred != preferredPaths.end() &&
        addmusicKSamples_.contains(
            normalizedKey(preferred->second)
        )) {
        return preferred->second;
    }

    const std::string lowerName =
        lowerText(drumName);
    int bestScore =
        std::numeric_limits<int>::min();
    const AddmusicKSampleInfo* best =
        nullptr;
    for (const AddmusicKSampleInfo& sample :
         addmusicKCatalog_) {
        if (sample.categories.empty() ||
            sample.categories.front() !=
                "Drum Kit") {
            continue;
        }
        int score = 0;
        for (const std::string& token :
             tokensOf(lowerName)) {
            if (lowerText(sample.displayName)
                    .find(token) !=
                std::string::npos) {
                score += 1'000;
            }
        }
        score -= static_cast<int>(
            sample.byteCount / 64
        );
        if (score > bestScore) {
            bestScore = score;
            best = &sample;
        }
    }
    return best == nullptr
        ? std::nullopt
        : std::optional<std::string>(
              best->relativePath
          );
}

int brrPitchWord(
    const BrrSample& sample,
    int midiPitch,
    double semitoneOffset,
    bool fixedPercussionPitch
) {
    if (fixedPercussionPitch && !sample.pitchPercussionFromRoot) {
        return std::clamp(
            static_cast<int>(
                std::lround(
                    static_cast<double>(
                        sample.tuningMultiplier()
                    ) *
                    std::pow(
                        2.0,
                        semitoneOffset / 12.0
                    )
                )
            ),
            0,
            0x3FFF
        );
    }
    const double signedTuning =
        sample.tuning >= 128
            ? static_cast<double>(
                  sample.tuning - 256
              )
            : static_cast<double>(
                  sample.tuning
              );
    const double signedSubtuning =
        sample.subtuning >= 128
            ? static_cast<double>(
                  sample.subtuning - 256
              )
            : static_cast<double>(
                  sample.subtuning
              );
    const double pitch =
        static_cast<double>(
            midiPitch - sample.basePitch
        ) +
        signedTuning / 256.0 +
        signedSubtuning / 65'536.0 +
        semitoneOffset;
    double value =
        4'096.0 *
        (static_cast<double>(
             sample.sampleRate
         ) /
         32'000.0) *
        std::pow(2.0, pitch / 12.0);
    if (sample.autoOctaveClamp) {
        while (std::lround(value) > 0x3FFF) {
            value /= 2.0;
        }
    }
    return std::clamp(
        static_cast<int>(std::lround(value)),
        0,
        0x3FFF
    );
}

PcmSample WavCodec::readMono(const std::filesystem::path& path) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream) {
        throw std::runtime_error(
            "Unable to open WAV sample: " + path.string()
        );
    }

    char chunk[4];
    stream.read(chunk, 4);
    if (std::string(chunk, 4) != "RIFF") {
        throw std::runtime_error("Invalid WAV file: " + path.string());
    }
    readU32(stream);
    stream.read(chunk, 4);
    if (std::string(chunk, 4) != "WAVE") {
        throw std::runtime_error("Invalid WAV container: " + path.string());
    }

    PcmSample sample;
    int channels = 0;
    int bitsPerSample = 0;
    while (stream.good()) {
        stream.read(chunk, 4);
        if (stream.gcount() != 4) {
            break;
        }
        const std::string chunkId(chunk, 4);
        const std::uint32_t size = readU32(stream);
        if (chunkId == "fmt ") {
            const std::uint16_t format = readU16(stream);
            channels = readU16(stream);
            sample.sampleRate =
                static_cast<int>(readU32(stream));
            readU32(stream);
            readU16(stream);
            bitsPerSample = readU16(stream);
            if (format != 1 || channels < 1 || bitsPerSample != 16) {
                throw std::runtime_error(
                    "WAV samples must be uncompressed 16-bit PCM"
                );
            }
            stream.seekg(
                static_cast<std::streamoff>(size - 16),
                std::ios::cur
            );
        } else if (chunkId == "data") {
            const std::size_t frameCount =
                size / static_cast<std::size_t>(channels * 2);
            sample.samples.reserve(frameCount);
            for (std::size_t frame = 0;
                 frame < frameCount;
                 ++frame) {
                std::int32_t mixed = 0;
                for (int channel = 0;
                     channel < channels;
                     ++channel) {
                    const std::uint16_t raw = readU16(stream);
                    mixed += static_cast<std::int16_t>(raw);
                }
                sample.samples.push_back(
                    static_cast<std::int16_t>(mixed / channels)
                );
            }
        } else {
            stream.seekg(size, std::ios::cur);
        }
        if (!sample.samples.empty()) {
            break;
        }
    }

    if (sample.sampleRate <= 0 || sample.samples.empty()) {
        throw std::runtime_error(
            "WAV sample contains no usable PCM data"
        );
    }
    return sample;
}

namespace {

// The pre-emphasis of one frame before it is clamped to 16 bits. It is a
// linear filter: a frame 35% of its deviation from the local Gaussian average
// is added back, so a peak can reach 1.35 times its input.
double emphasizedFrame(const std::vector<std::int16_t>& samples, std::size_t index) {
    const double previous = static_cast<double>(
        samples[index == 0 ? 0 : index - 1]
    );
    const double current = static_cast<double>(samples[index]);
    const double next = static_cast<double>(
        samples[index + 1 < samples.size() ? index + 1 : index]
    );
    const double gaussian = (previous + current + current + next) / 4.0;
    return current + (current - gaussian) * 0.35;
}

} // namespace

std::vector<std::int16_t> BrrEncoder::gaussianPreEmphasis(
    const std::vector<std::int16_t>& samples
) {
    std::vector<std::int16_t> filtered(samples.size());
    for (std::size_t index = 0;
         index < samples.size();
         ++index) {
        filtered[index] =
            static_cast<std::int16_t>(std::clamp(
                std::lround(emphasizedFrame(samples, index)),
                static_cast<long>(std::numeric_limits<std::int16_t>::min()),
                static_cast<long>(std::numeric_limits<std::int16_t>::max())
            ));
    }
    return filtered;
}

double BrrEncoder::gaussianPreEmphasisPeak(
    const std::vector<std::int16_t>& samples
) {
    double peak = 0.0;
    for (std::size_t index = 0; index < samples.size(); ++index) {
        peak = std::max(peak, std::abs(emphasizedFrame(samples, index)));
    }
    return peak;
}

namespace {

// Decoder history in the S-DSP's own domains: previous is the last output
// sample; beforePrevious is the sample before it.
struct BrrHistory {
    int previous = 0;
    int beforePrevious = 0;
};

// The part of one BRR decoder step that depends only on the filter and the
// history. It does not depend on the nibble, so the encoder computes it once
// per sample position.
int brrPredictor(int filter, const BrrHistory& history) {
    const int p1 = history.previous;
    const int p2 = history.beforePrevious >> 1;
    int s = 0;
    if (filter == 1) {
        s += p1 >> 1;
        s += (-p1) >> 5;
    } else if (filter == 2) {
        s += p1;
        s -= p2;
        s += p2 >> 4;
        s += (p1 * -3) >> 6;
    } else if (filter == 3) {
        s += p1;
        s -= p2;
        s += (p1 * -13) >> 7;
        s += (p2 * 3) >> 4;
    }
    return s;
}

// Output of one S-DSP BRR decoder step, bit-exact with snes_spc's
// SPC_DSP::decode_brr: the nibble is scaled by its range, the predictor is
// added, and the result is stored as a 16-bit output sample.
int brrOutput(int nibble, int range, int predictor) {
    const int s = std::clamp(
        ((nibble * (1 << range)) >> 1) + predictor,
        -32'768,
        32'767
    );
    return static_cast<std::int16_t>(s * 2);
}


struct BrrBlock {
    int filter = 0;
    int range = 0;
    std::array<int, 16> nibbles{};
    std::array<int, 16> decoded{};
    std::int64_t error = std::numeric_limits<std::int64_t>::max();
    BrrHistory end;
};

// Closed-loop search: every filter and range is tried, and each nibble is
// chosen against the decoder's actual output so prediction errors do not
// accumulate. Keeps the block with the smallest squared error. With
// `historyFree`, only filter 0 is tried, so the block decodes the same
// whatever history the voice has.
BrrBlock encodeBrrBlock(
    const std::int16_t* target,
    const BrrHistory& start,
    bool historyFree
) {
    BrrBlock best;
    const int filterCount = historyFree ? 1 : 4;
    for (int filter = 0; filter < filterCount; ++filter) {
        for (int range = 0; range <= 12; ++range) {
            BrrBlock candidate;
            candidate.filter = filter;
            candidate.range = range;
            BrrHistory history = start;
            std::int64_t error = 0;
            bool cannotWin = false;
            for (int index = 0; index < 16; ++index) {
                const int x = target[index];
                const int predictor =
                    brrPredictor(filter, history);
                const int prediction =
                    brrOutput(0, range, predictor);
                // Same as std::lround((x - prediction) / 2^range), with
                // halves rounded away from zero, in integer arithmetic.
                const int difference = x - prediction;
                const int divisor = 1 << range;
                const int rounded =
                    (2 * std::abs(difference) + divisor) /
                    (2 * divisor);
                const int estimate =
                    difference < 0 ? -rounded : rounded;
                int chosenNibble = 0;
                int chosenOutput = 0;
                std::int64_t chosenError =
                    std::numeric_limits<std::int64_t>::max();
                for (int nibble = estimate - 1;
                     nibble <= estimate + 1;
                     ++nibble) {
                    const int clamped = clampNibble(nibble);
                    const int output =
                        brrOutput(clamped, range, predictor);
                    const std::int64_t difference = output - x;
                    const std::int64_t candidateError =
                        difference * difference;
                    if (candidateError < chosenError ||
                        (candidateError == chosenError &&
                         std::abs(clamped) < std::abs(chosenNibble))) {
                        chosenError = candidateError;
                        chosenNibble = clamped;
                        chosenOutput = output;
                    }
                }
                candidate.nibbles[index] = chosenNibble;
                candidate.decoded[index] = chosenOutput;
                error += chosenError;
                // Errors only grow, so a candidate that has already reached
                // the best error so far can never replace it.
                if (error >= best.error) {
                    cannotWin = true;
                    break;
                }
                history.beforePrevious = history.previous;
                history.previous = chosenOutput;
            }
            if (cannotWin) {
                continue;
            }
            candidate.error = error;
            candidate.end = history;
            if (candidate.error < best.error) {
                best = candidate;
            }
        }
    }
    return best;
}

} // namespace

BrrSample BrrEncoder::encode(
    const PcmSample& sample,
    int loopStartSample,
    const std::vector<int>& historyFreeBlocks
) {
    if (sample.samples.empty()) {
        throw std::invalid_argument("Cannot BRR-encode an empty sample");
    }

    std::vector<std::int16_t> pcm =
        gaussianPreEmphasis(sample.samples);
    while (pcm.size() % 16 != 0) {
        pcm.push_back(0);
    }

    const int effectiveLoopStart =
        loopStartSample >= 0
            ? loopStartSample
            : sample.loopStartSample;
    const std::size_t blockCount = pcm.size() / 16;
    const std::size_t loopStart =
        std::min(
            std::clamp(
                static_cast<std::size_t>(
                    std::max(0, effectiveLoopStart)
                ),
                std::size_t{0},
                pcm.size() - 1
            ) / 16,
            blockCount - 1
        );

    BrrSample encoded;
    encoded.sampleRate = sample.sampleRate;
    encoded.basePitch = sample.basePitch;
    encoded.priority = sample.priority;
    encoded.loopStartBlock = static_cast<int>(loopStart);

    // A looping sample resumes with the decoder history left by its last
    // block, not the history of the block before the loop start. Each pass
    // encodes the blocks again using the previous pass's exit state, which
    // converges after a few passes.
    const int passes = sample.loop ? 3 : 1;
    BrrHistory loopEntry;
    std::vector<BrrBlock> blocks(blockCount);
    // Blocks a voice starts decoding at: block 0 and every 9xx target.
    std::vector<bool> historyFree(blockCount, false);
    historyFree[0] = true;
    for (const int block : historyFreeBlocks) {
        if (block >= 0 && static_cast<std::size_t>(block) < blockCount) {
            historyFree[static_cast<std::size_t>(block)] = true;
        }
    }
    for (int pass = 0; pass < passes; ++pass) {
        BrrHistory history;
        for (std::size_t block = 0; block < blockCount; ++block) {
            if (sample.loop && block == loopStart && pass > 0) {
                history = loopEntry;
            }
            // The S-DSP keeps the decoder history of a voice's previous note
            // across key-on, so a block a voice starts at must not depend on
            // it. A history near full scale overshoots and wraps, and the
            // filter then runs away. Filter 0 ignores history.
            blocks[block] = encodeBrrBlock(
                &pcm[block * 16],
                history,
                historyFree[block]
            );
            history = blocks[block].end;
        }
        // A pass depends only on the history it enters the loop with. Once a
        // pass leaves the same history it entered with, the next pass would
        // reproduce these blocks exactly, so the search stops here.
        const bool converged =
            pass > 0 &&
            history.previous == loopEntry.previous &&
            history.beforePrevious == loopEntry.beforePrevious;
        loopEntry = history;
        if (converged) {
            break;
        }
    }

    encoded.bytes.reserve(blockCount * 9);
    for (std::size_t block = 0; block < blockCount; ++block) {
        const BrrBlock& chosen = blocks[block];
        std::uint8_t header = static_cast<std::uint8_t>(
            (chosen.range << 4) | (chosen.filter << 2)
        );
        const bool finalBlock = block + 1 == blockCount;
        if (sample.loop && finalBlock) {
            header |= 0x02;
        }
        if (finalBlock) {
            header |= 0x01;
        }
        encoded.bytes.push_back(header);

        for (int index = 0; index < 16; index += 2) {
            encoded.bytes.push_back(
                static_cast<std::uint8_t>(
                    ((chosen.nibbles[index] & 0x0F) << 4) |
                    (chosen.nibbles[index + 1] & 0x0F)
                )
            );
        }
    }

    return encoded;
}

std::size_t BrrEncoder::encodedBytes(std::size_t frames) {
    return (frames + 15) / 16 * 9;
}

void SampleBank::addSource(int midiPitch, PcmSample sample) {
    sources_[midiPitch] = std::move(sample);
}

void SampleBank::addBakedSource(
    int bakedSampleId,
    PcmSample sample
) {
    bakedSources_[bakedSampleId] = std::move(sample);
}

PcmSample SampleBank::sourceForPitch(int midiPitch) const {
    if (sources_.empty()) {
        return fallback(midiPitch);
    }
    auto nearest = sources_.lower_bound(midiPitch);
    if (nearest == sources_.end()) {
        return std::prev(nearest)->second;
    }
    if (nearest == sources_.begin()) {
        return nearest->second;
    }
    auto previous = std::prev(nearest);
    return (midiPitch - previous->first) <
               (nearest->first - midiPitch)
        ? previous->second
        : nearest->second;
}

PcmSample SampleBank::sourceForBakedSample(
    int bakedSampleId,
    int midiPitch
) const {
    const auto found = bakedSources_.find(bakedSampleId);
    return found != bakedSources_.end()
        ? found->second
        : sourceForPitch(midiPitch);
}

PcmSample SampleBank::fallback(int midiPitch, int variant) {
    constexpr int sampleRate = 16'000;
    constexpr std::size_t sampleCount = 256;
    PcmSample sample;
    sample.sampleRate = sampleRate;
    sample.basePitch = midiPitch;
    sample.loop = true;
    sample.samples.resize(sampleCount);

    const double frequency =
        440.0 * std::pow(
            2.0,
            (static_cast<double>(midiPitch) - 69.0) / 12.0
        );
    for (std::size_t index = 0;
         index < sampleCount;
         ++index) {
        const double phase =
            2.0 * std::numbers::pi *
            frequency *
            static_cast<double>(index) /
            static_cast<double>(sampleRate);
        double value = std::sin(phase);
        if (variant % 3 == 1) {
            value += 0.35 * std::sin(phase * 2.0);
        } else if (variant % 3 == 2) {
            value = std::tanh(std::sin(phase) * 1.8);
        }
        sample.samples[index] =
            static_cast<std::int16_t>(
                std::clamp(
                    value * 24'000.0,
                    -32'768.0,
                    32'767.0
                )
            );
    }
    return sample;
}

PcmSample SampleBank::universalPlaceholder() {
    PcmSample sample;
    sample.sampleRate = 4'186;
    sample.basePitch = 60;
    sample.loop = true;
    sample.priority = 100;
    sample.samples = {
        0, 8'000, 16'000, 24'000,
        30'000, 24'000, 16'000, 8'000,
        0, -8'000, -16'000, -24'000,
        -30'000, -24'000, -16'000, -8'000,
        0, 8'000, 16'000, 24'000,
        30'000, 24'000, 16'000, 8'000,
        0, -8'000, -16'000, -24'000,
        -30'000, -24'000, -16'000, -8'000
    };
    return sample;
}

} // namespace midi2spc
