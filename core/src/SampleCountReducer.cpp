#include "midi2spc/SampleCountReducer.h"

#include "midi2spc/GmInstruments.h"

#include <algorithm>
#include <limits>
#include <map>
#include <tuple>
#include <utility>

namespace midi2spc {
namespace {

bool sameIdentity(
    const SampleIdentity& left,
    const SampleIdentity& right
) {
    return left.sourceId == right.sourceId &&
           left.gmProgram == right.gmProgram &&
           left.bakedChord == right.bakedChord &&
           left.percussion == right.percussion &&
           left.bundledSamplePath ==
               right.bundledSamplePath &&
           left.gmBank == right.gmBank &&
           left.soundFontKey ==
               right.soundFontKey;
}

} // namespace

SampleCountReductionResult SampleCountReducer::reduce(
    const std::vector<SampleIdentity>& identities,
    const OptimizerConfig& config
) {
    SampleCountReductionResult result;
    for (std::size_t index = 0;
         index < identities.size();
         ++index) {
        const auto found =
            std::find_if(
                result.samples.begin(),
                result.samples.end(),
                [&](const SampleIdentity& existing) {
                    return sameIdentity(
                        existing,
                        identities[index]
                    );
                }
            );
        if (found == result.samples.end()) {
            result.assignment.push_back(
                result.samples.size()
            );
            result.samples.push_back(identities[index]);
        } else {
            result.assignment.push_back(
                static_cast<std::size_t>(
                    std::distance(result.samples.begin(), found)
                )
            );
        }
    }

    const std::size_t hardwareLimit = 256;
    const std::size_t configuredLimit =
        config.enableSampleCountReduction
            ? static_cast<std::size_t>(std::clamp(
                config.maxAllowedSamples,
                8,
                256
            ))
            : hardwareLimit;
    const std::size_t limit =
        std::min(hardwareLimit, configuredLimit);

    std::vector<std::size_t> redirects(result.samples.size());
    std::vector<std::size_t> usage(result.samples.size(), 0);
    for (std::size_t index = 0;
         index < result.assignment.size();
         ++index) {
        ++usage[result.assignment[index]];
    }
    for (std::size_t index = 0;
         index < redirects.size();
         ++index) {
        redirects[index] = index;
    }

    auto uniqueCount = [&]() {
        std::map<std::size_t, bool> unique;
        for (const std::size_t redirect : redirects) {
            unique[redirect] = true;
        }
        return unique.size();
    };

    if (config.enableSampleCountReduction &&
        config.shareSamplesAcrossSimilarGmPrograms) {
        std::map<int, std::size_t> familyRepresentative;
        for (std::size_t index = 0;
             index < result.samples.size();
             ++index) {
            const SampleIdentity& sample =
                result.samples[index];
            if (sample.bakedChord ||
                sample.percussion ||
                sample.locked) {
                continue;
            }
            const int family =
                gmProgramFamily(sample.gmProgram);
            auto [entry, inserted] =
                familyRepresentative.emplace(family, index);
            if (!inserted) {
                redirects[index] = entry->second;
            }
        }
    }

    auto nearest = [&](std::size_t victim) {
        const SampleIdentity& source =
            result.samples[victim];
        std::size_t best = victim;
        std::size_t bestUsage = 0;
        int bestDistance =
            std::numeric_limits<int>::max();
        for (std::size_t index = 0;
             index < result.samples.size();
             ++index) {
            if (index == victim || redirects[index] == victim) {
                continue;
            }
            if (redirects[index] != index) {
                continue;
            }
            const SampleIdentity& target =
                result.samples[index];
            if (source.percussion != target.percussion) {
                continue;
            }
            if (target.locked || source.locked) {
                continue;
            }
            const int distance =
                source.gmProgram < 0 ||
                target.gmProgram < 0
                    ? std::numeric_limits<int>::max()
                    : std::abs(
                        source.gmProgram - target.gmProgram
                    );
            if (distance < bestDistance ||
                (distance == bestDistance &&
                 usage[index] > bestUsage)) {
                best = index;
                bestDistance = distance;
                bestUsage = usage[index];
            }
        }
        return best;
    };

    if (config.enableSampleCountReduction) {
        while (uniqueCount() > limit) {
            std::size_t victim = redirects.size();
            if (config.disableChordBakingWhenSampleLimited) {
                for (std::size_t index = 0;
                     index < result.samples.size();
                     ++index) {
                    if (redirects[index] != index ||
                        !result.samples[index].bakedChord) {
                        continue;
                    }
                    if (victim == redirects.size() ||
                        usage[index] < usage[victim]) {
                        victim = index;
                    }
                }
            }
            if (victim == redirects.size()) {
                for (std::size_t index = 0;
                     index < result.samples.size();
                     ++index) {
                    if (redirects[index] != index) {
                        continue;
                    }
                    if (victim == redirects.size() ||
                        usage[index] < usage[victim]) {
                        victim = index;
                    }
                }
            }
            const std::size_t target = nearest(victim);
            if (target == victim ||
                target >= redirects.size()) {
                break;
            }
            const std::size_t newRoot = redirects[target];
            for (std::size_t index = 0;
                 index < redirects.size();
                 ++index) {
                if (redirects[index] == victim) {
                    redirects[index] = newRoot;
                }
            }
            usage[target] += usage[victim];
            result.reasons.push_back(
                "Consolidated sample " +
                std::to_string(
                    result.samples[victim].sourceId
                ) + " into sample " +
                std::to_string(
                    result.samples[target].sourceId
                )
            );
        }
    }

    std::vector<std::size_t> remap(
        result.samples.size(),
        result.samples.size()
    );
    std::vector<SampleIdentity> compacted;
    for (std::size_t index = 0;
         index < result.samples.size();
         ++index) {
        const std::size_t target = redirects[index];
        if (remap[target] == result.samples.size()) {
            remap[target] = compacted.size();
            compacted.push_back(result.samples[target]);
        }
    }
    for (std::size_t index = 0;
         index < result.assignment.size();
         ++index) {
        result.assignment[index] =
            remap[redirects[result.assignment[index]]];
    }
    result.samples = std::move(compacted);
    result.requiredSampleCount = result.samples.size();
    return result;
}

} // namespace midi2spc
