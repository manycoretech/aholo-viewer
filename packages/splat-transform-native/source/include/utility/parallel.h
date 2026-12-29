#pragma once
#include <utility/thread_pool.h>
#include <algorithm>
#include <atomic>
#include <concepts>
#include <cstddef>

namespace splat_transform::utility::threading {
// Bound the queue to at most one helper task per worker while running work on the calling
// thread as well. TaskGroup supports calls made by a worker of the same pool and joins every
// helper before unwinding.
template<std::invocable<size_t, size_t> F>
void parallel_chunks(size_t count, size_t grain, F&& fn, size_t worker_limit = 0) {
    if (count == 0) {
        return;
    }
    grain = std::max<size_t>(grain, size_t { 1 });
    if (worker_limit == 1 || count <= grain) {
        fn(size_t { 0 }, count);
        return;
    }
    auto& pool = default_pool();
    const size_t pool_threads = pool.thread_count();
    if (pool_threads <= 1) {
        fn(size_t { 0 }, count);
        return;
    }
    const size_t num_chunks = (count - 1) / grain + 1;
    const size_t max_workers = worker_limit > 0 ? std::min(pool_threads, worker_limit) : pool_threads;
    const size_t workers = std::min(max_workers, num_chunks);
    if (workers <= 1) {
        fn(size_t { 0 }, count);
        return;
    }

    std::atomic<size_t> next_chunk { 0 };
    auto run_worker = [&] {
        for (size_t chunk = next_chunk.fetch_add(1, std::memory_order_relaxed); chunk < num_chunks;
             chunk = next_chunk.fetch_add(1, std::memory_order_relaxed)) {
            const size_t begin = chunk * grain;
            const size_t end = begin + std::min(grain, count - begin);
            fn(begin, end);
        }
    };
    TaskGroup<void> tasks(pool, workers - 1);
    for (size_t w = 1; w < workers; ++w) {
        tasks.submit(run_worker);
    }
    run_worker();
    for (size_t i = 0; i < tasks.size(); ++i) {
        tasks.get(i);
    }
}
} // namespace splat_transform::utility::threading
