#include "midi2spc/EmbeddedSample.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <string_view>

namespace midi2spc {
namespace {

constexpr std::string_view kPrefix = "embedded:";

} // namespace

std::string formatEmbeddedPath(int sample, int block, double cents) {
    std::string path = std::string(kPrefix) + std::to_string(sample);
    if (block >= 0) {
        path += "@" + std::to_string(block);
    }
    if (cents != 0.0) {
        char text[64];
        std::snprintf(text, sizeof text, ":%.3f", cents);
        path += text;
    }
    return path;
}

std::optional<EmbeddedPath> parseEmbeddedPath(const std::string& path) {
    if (path.compare(0, kPrefix.size(), kPrefix) != 0) {
        return std::nullopt;
    }
    EmbeddedPath parsed;
    std::size_t position = kPrefix.size();

    const auto readInteger = [&](int& value) {
        std::size_t end = position;
        while (end < path.size() &&
               std::isdigit(static_cast<unsigned char>(path[end])) != 0) {
            ++end;
        }
        if (end == position) {
            return false;
        }
        value = std::atoi(path.substr(position, end - position).c_str());
        position = end;
        return true;
    };

    if (!readInteger(parsed.sample)) {
        return std::nullopt;
    }
    if (position < path.size() && path[position] == '@') {
        ++position;
        if (!readInteger(parsed.block)) {
            return std::nullopt;
        }
    }
    if (position < path.size() && path[position] == ':') {
        ++position;
        char* parsedEnd = nullptr;
        const std::string text = path.substr(position);
        parsed.cents = std::strtod(text.c_str(), &parsedEnd);
        if (parsedEnd == text.c_str()) {
            return std::nullopt;
        }
        position += static_cast<std::size_t>(parsedEnd - text.c_str());
    }
    if (position != path.size()) {
        return std::nullopt;
    }
    return parsed;
}

} // namespace midi2spc
