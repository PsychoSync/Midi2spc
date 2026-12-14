#include "midi2spc/OriginalRender.h"

#include "xmp.h"

#include <cstring>
#include <memory>
#include <stdexcept>

namespace midi2spc {
namespace {

// Stops a module that never reaches its loop point. Ten minutes covers any
// tracker song that is meant to be heard once.
constexpr int kMaxSeconds = 600;

struct Context {
    xmp_context handle = xmp_create_context();
    ~Context() {
        if (handle != nullptr) {
            xmp_free_context(handle);
        }
    }
};

} // namespace

std::vector<std::int16_t> renderTrackerOriginal(
    const std::string& path,
    int sampleRate
) {
    Context context;
    if (context.handle == nullptr) {
        throw std::runtime_error("Unable to start libxmp");
    }
    if (xmp_load_module(context.handle, path.c_str()) != 0) {
        throw std::runtime_error("libxmp could not load " + path);
    }
    struct Loaded {
        xmp_context handle;
        ~Loaded() {
            xmp_end_player(handle);
            xmp_release_module(handle);
        }
    } loaded{context.handle};
    if (xmp_start_player(context.handle, sampleRate, 0) != 0) {
        throw std::runtime_error("libxmp could not start playback");
    }

    // Default output is 16-bit stereo, two channels of int16 per frame.
    std::vector<std::int16_t> stereo;
    stereo.reserve(static_cast<std::size_t>(sampleRate) * 2 * 60);
    const std::size_t maxSamples =
        static_cast<std::size_t>(sampleRate) * 2 * kMaxSeconds;
    xmp_frame_info info{};
    while (xmp_play_frame(context.handle) == 0) {
        xmp_get_frame_info(context.handle, &info);
        if (info.loop_count > 0 || stereo.size() >= maxSamples) {
            break;
        }
        if (info.buffer != nullptr && info.buffer_size > 0) {
            const std::size_t count =
                static_cast<std::size_t>(info.buffer_size) / sizeof(std::int16_t);
            const std::size_t old = stereo.size();
            stereo.resize(old + count);
            std::memcpy(
                stereo.data() + old,
                info.buffer,
                count * sizeof(std::int16_t)
            );
        }
    }
    return stereo;
}

} // namespace midi2spc
