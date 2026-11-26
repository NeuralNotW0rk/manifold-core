// Runs independent work across the CPU's cores.
#pragma once

#include <algorithm>
#include <cstddef>
#include <thread>
#include <vector>

namespace manifold {

// Calls body(begin, end) for contiguous ranges covering [0, count), each on
// its own thread (the last on the caller's). The ranges must not depend on
// each other: results are then the same however many threads run them.
template <class Body>
void parallelRanges(size_t count, Body&& body)
{
    const size_t threads = std::min<size_t>(std::max(1u, std::thread::hardware_concurrency()), count);
    if (threads <= 1) {
        if (count > 0)
            body(size_t(0), count);
        return;
    }
    std::vector<std::thread> pool;
    pool.reserve(threads - 1);
    const size_t chunk = (count + threads - 1) / threads;
    for (size_t t = 0; t + 1 < threads; ++t) {
        const size_t begin = t * chunk;
        const size_t end = std::min(count, begin + chunk);
        if (begin < end)
            pool.emplace_back([&body, begin, end] { body(begin, end); });
    }
    const size_t last = (threads - 1) * chunk;
    if (last < count)
        body(last, count);
    for (std::thread& t : pool)
        t.join();
}

} // namespace manifold
