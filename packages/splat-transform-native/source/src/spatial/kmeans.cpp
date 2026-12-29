#include "cluster_gpu.h"
#include "cluster_schedule.h"
#include <spatial/clustering.h>
#include <storage/tiered_cache.h>
#include <utility/logger.h>
#include <utility/random.h>
#include <utility/thread_pool.h>
#include <ankerl/unordered_dense.h>
#include <algorithm>
#include <limits>
#include <utility>
#include <vector>

namespace splat_transform::spatial {
Clustering k_means(FeatureView points, size_t count, size_t iterations) {
    const auto rows = points.rows();
    const auto dims = points.dimensions();
    if (!rows || !count || rows < count) {
        return detail::point_palette(points);
    }
    auto cache = storage::TieredCache::current();
    auto labels_reservation = cache->budget().reserve_compute(
        static_cast<uint64_t>(rows) * sizeof(uint32_t) + static_cast<uint64_t>(count) * dims * sizeof(float)
    );
    Clustering result { decltype(Clustering::centroids)(static_cast<Eigen::Index>(count), static_cast<Eigen::Index>(dims)),
        std::vector<uint32_t>(rows) };
    auto& rng = utility::default_random();
    auto random_index = [&](size_t upper) { return static_cast<size_t>((static_cast<uint64_t>(rng()) * upper) >> 32); };
    auto seed_one = [&](size_t entry, size_t row) {
        const size_t page = row >> splat::Splat::PAGE_SHIFT;
        const size_t local = row & splat::Splat::PAGE_MASK;
        auto chunk = points.pin_chunk(page, storage::PinHint::Streaming);
        for (size_t column = 0; column < dims; ++column) {
            result.centroids(static_cast<Eigen::Index>(entry), static_cast<Eigen::Index>(column)) = chunk(local, column);
        }
    };
    std::vector<std::pair<size_t, size_t>> initial_seeds;
    initial_seeds.reserve(count);
    {
        ankerl::unordered_dense::set<size_t> selected;
        selected.reserve(count);
        for (size_t entry = 0; entry < count; ++entry) {
            const size_t last = rows - count + entry;
            const size_t candidate = random_index(last + 1);
            const size_t row = selected.contains(candidate) ? last : candidate;
            selected.insert(row);
            initial_seeds.emplace_back(row, entry);
        }
    }
    copy_points_sorted(points, initial_seeds, result.centroids);
    initial_seeds.clear();
    initial_seeds.shrink_to_fit();

    auto& pool = utility::threading::default_pool();
    struct PartialAverage {
        std::vector<float> sums;
        std::vector<size_t> counts;
    };
    const uint64_t page_bytes = static_cast<uint64_t>(splat::Splat::PAGE_ROWS) * std::max<size_t>(1, dims) * sizeof(float);
    const uint64_t per_partial_bytes =
        static_cast<uint64_t>(count) * dims * sizeof(float) + static_cast<uint64_t>(count) * sizeof(size_t);
    const size_t max_threads = std::min(rows, pool.thread_count());
    const size_t threads = std::max<size_t>(
        1,
        static_cast<size_t>(cache->budget().recommended_concurrency(
            per_partial_bytes + page_bytes, static_cast<uint32_t>(max_threads)
        ))
    );
    auto partials_reservation = cache->budget().reserve_compute(per_partial_bytes * threads);
    std::vector<PartialAverage> partials(threads);
    for (auto& partial : partials) {
        partial.sums.resize(count * dims);
        partial.counts.resize(count);
    }
    const size_t per_thread = (rows + threads - 1) / threads;
    const size_t max_batch_rows = std::min<size_t>(MAX_CLUSTER_BATCH_ROWS, (per_thread + 127) / 128 * 128);
    auto setup_time = utility::logger().time("kmeans setup");
    ClusterSession session(points, count, max_batch_rows);
    setup_time.finish();
    const auto& perm = points.permutation();
    for (size_t step = 0; step < iterations; ++step) {
        utility::logger().info("kmeans iteration ", step + 1);
        for (auto& part : partials) {
            std::ranges::fill(part.sums, 0.0f);
            std::ranges::fill(part.counts, 0);
        }
        auto assign_time = utility::logger().time("kmeans assign");
        const size_t estimated_slices = (rows + max_batch_rows - 1) / std::max<size_t>(1, max_batch_rows);
        utility::threading::TaskGroup<void> tasks(pool, estimated_slices);
        size_t dispatched = 0;
        size_t submitted = 0;
        // Accumulate each ready slice immediately while its ColdSH pages are still hot in L1 RAM.
        session.assign(result.centroids, result.labels, [&](size_t ready) {
            if (ready <= dispatched) {
                return;
            }
            const size_t slice_begin = dispatched;
            const size_t slice_end = ready;
            dispatched = ready;
            const size_t slot = submitted % threads;
            if (submitted >= threads) {
                tasks.get(submitted - threads);
            }
            ++submitted;
            tasks.submit([&, slice_begin, slice_end, slot] {
                auto& part = partials[slot];
                size_t row = slice_begin;
                while (row < slice_end) {
                    const size_t page = row >> splat::Splat::PAGE_SHIFT;
                    const size_t page_start = page << splat::Splat::PAGE_SHIFT;
                    const size_t local_begin = row - page_start;
                    const size_t local_end = std::min(splat::Splat::PAGE_ROWS, slice_end - page_start);
                    auto chunk = points.pin_chunk(page, storage::PinHint::Streaming);
                    for (size_t local = local_begin; local < local_end; ++local) {
                        const auto label = result.labels[page_start + local];
                        ++part.counts[label];
                        const auto sh = chunk.sh_row(local);
                        float* dst = part.sums.data() + static_cast<size_t>(label) * dims;
                        for (size_t column = 0; column < dims; ++column) {
                            dst[column] += sh[perm[column]];
                        }
                    }
                    row = page_start + local_end;
                }
            });
        });
        assign_time.finish();
        auto update_time = utility::logger().time("kmeans update tail");
        const size_t first_remaining = submitted > threads ? submitted - threads : 0;
        for (size_t task = first_remaining; task < submitted; ++task) {
            tasks.get(task);
        }
        for (size_t entry = 0; entry < count; ++entry) {
            auto center = result.centroids.row(static_cast<Eigen::Index>(entry));
            center.setZero();
            size_t population = 0;
            for (const auto& part : partials) {
                population += part.counts[entry];
                const float* src = part.sums.data() + entry * dims;
                for (size_t column = 0; column < dims; ++column) {
                    center[static_cast<Eigen::Index>(column)] += src[column];
                }
            }
            if (population) {
                center *= 1.0f / static_cast<float>(population);
            } else {
                seed_one(entry, random_index(rows));
            }
        }
    }
    return result;
}
} // namespace splat_transform::spatial
