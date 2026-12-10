#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <thread>
#include <vector>

namespace midi2spc {

// Runs work(index) for every index in [0, count). Indices go to a pool of
// threads in order, so callers that want the largest jobs first should sort
// their indices that way. The pool runs inline when `enabled` is false or
// there is at most one job. `configuredWorkers` of 0 uses every core.
template <typename Work>
void parallelFor(
    std::size_t count,
    bool enabled,
    int configuredWorkers,
    Work&& work
) {
    if (!enabled || count < 2) {
        for (std::size_t index = 0; index < count; ++index) {
            work(index);
        }
        return;
    }

    const unsigned hardware =
        std::max(1U, std::thread::hardware_concurrency());
    const std::size_t requested =
        configuredWorkers > 0
            ? static_cast<std::size_t>(configuredWorkers)
            : static_cast<std::size_t>(hardware);
    const std::size_t workerCount =
        std::min({count, requested, std::size_t{16}});
    std::atomic<std::size_t> next{0};
    std::vector<std::thread> workers;
    workers.reserve(workerCount);
    for (std::size_t worker = 0;
         worker < workerCount;
         ++worker) {
        workers.emplace_back([&]() {
            for (;;) {
                const std::size_t index =
                    next.fetch_add(1, std::memory_order_relaxed);
                if (index >= count) {
                    break;
                }
                work(index);
            }
        });
    }
    for (std::thread& worker : workers) {
        worker.join();
    }
}

} // namespace midi2spc
