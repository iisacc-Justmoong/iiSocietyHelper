#pragma once
#include <algorithm>
#include <atomic>
#include <future>
#include <vector>

namespace iiSocietyHelper::detail {
/// Each index has one writer. The caller participates, with at most three
/// extra I/O threads per scan. Futures always join before the borrowed input
/// or output slots expire, including on an exception. No partial result escapes.
template<class Read>
auto readSections(std::size_t count, const Read &read)
{
    std::vector<std::invoke_result_t<Read, std::size_t>> results(count);
    std::atomic_size_t next{0};
    const auto run = [&] {
        for (;;) {
            const auto i = next.fetch_add(1, std::memory_order_relaxed);
            if (i >= count) return;
            results[i] = read(i);
        }
    };
    std::vector<std::future<void>> workers;
#if !defined(__EMSCRIPTEN__) || defined(__EMSCRIPTEN_PTHREADS__)
    constexpr std::size_t maxReaders = 4;
    for (std::size_t i = 1; i < std::min(count, maxReaders); ++i) {
        try { workers.push_back(std::async(std::launch::async, run)); }
        catch (const std::system_error &) { break; } // Finish with admitted readers.
    }
#endif
    run();
    for (auto &worker : workers) worker.get();
    return results;
}
} // namespace iiSocietyHelper::detail
