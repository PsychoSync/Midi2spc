#include "midi2spc/SongLoader.h"

#include "midi2spc/IrLowering.h"
#include "midi2spc/TrackerEchoDetector.h"
#include "midi2spc/TrackerLoader.h"
#include "midi2spc/TrackerSamplePipeline.h"
#include "midi2spc/TrackerUnroller.h"

#include <algorithm>
#include <cctype>
#include <filesystem>

namespace midi2spc {
namespace {

std::string lowercaseExtension(const std::string& path) {
    std::string extension = std::filesystem::path(path).extension().string();
    std::transform(
        extension.begin(),
        extension.end(),
        extension.begin(),
        [](unsigned char character) {
            return static_cast<char>(std::tolower(character));
        }
    );
    return extension;
}

} // namespace

bool isTrackerSongPath(const std::string& path) {
    const std::string extension = lowercaseExtension(path);
    return extension == ".mod" || extension == ".s3m" ||
           extension == ".xm" || extension == ".it";
}

bool isSupportedSongPath(const std::string& path) {
    const std::string extension = lowercaseExtension(path);
    return extension == ".mid" || extension == ".midi" ||
           isTrackerSongPath(path);
}

SongIR loadSongAsSongIR(const std::string& path, const OptimizerConfig& config) {
    if (isTrackerSongPath(path)) {
        return loadTrackerAsSongIR(path, config);
    }
    return parseMidiFile(path);
}

SongIR loadTrackerAsSongIR(const std::string& path, const OptimizerConfig& config) {
    tracker::TrackerModule module = tracker::loadTrackerModule(path);

    tracker::TrackerEchoDetection echo;
    tracker::UnrollOptions unrollOptions;
    if (config.detectEchoChannels) {
        echo = tracker::detectTrackerEchoChannels(module);
        unrollOptions.echoSendChannels = echo.sendChannels;
    }

    const tracker::UnrolledTracker unrolled =
        tracker::unrollTracker(module, unrollOptions);
    const tracker::TrackerSamplePlan plan =
        tracker::buildTrackerSamplePlan(module, unrolled.usage);
    SongIR song = ir::toSongIR(unrolled.song, plan);
    song.echo_hint = echo.hint;
    return song;
}

} // namespace midi2spc
