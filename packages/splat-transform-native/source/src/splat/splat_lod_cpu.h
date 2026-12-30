#pragma once
#include <splat/splat.h>
#include <storage/tiered_cache.h>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>

namespace splat_transform::splat {

// True simultaneous peak working-set bytes for a block currently holding `rows` active splats.
// KDTree, GaussianCache (184 B/splat), order32/stable_sort, and next WorkingCloud run in
// non-overlapping scoped phases.
constexpr uint64_t estimate_lod_bytes(size_t rows, size_t attr_count) noexcept {
    return static_cast<uint64_t>(rows) * (664ULL + static_cast<uint64_t>(attr_count) * 4ULL);
}

// Mean single-block Step-0 physical working set for user-facing budget warnings
// (WorkingCloud + 184 B GaussianCache + typical K/2 = 8 undirected edges + ~40 B heap overhead).
constexpr uint64_t estimate_lod_warning_bytes(size_t rows, size_t attr_count) noexcept {
    return static_cast<uint64_t>(rows) * (352ULL + static_cast<uint64_t>(attr_count) * 4ULL);
}

class CpuLodCloud {
public:
    struct State;

    explicit CpuLodCloud(State& state) noexcept : state_(state) {}
    CpuLodCloud(const CpuLodCloud&) = delete;
    CpuLodCloud& operator=(const CpuLodCloud&) = delete;

    size_t load_pruned_splat(const Splat& input, bool sanitize_scales);
    void notify_size_changed() noexcept;
    size_t size() const noexcept;
    void reduce_inplace(size_t block_id, size_t target_count, float scale_boost);
    Splat to_splat(std::shared_ptr<storage::TieredCache> cache) const;

private:
    State& state_;
};

using CpuBlockRunner = std::function<void(size_t index, Splat block, CpuLodCloud& cloud)>;

void run_cpu_blocked_lod(
    std::span<Splat> blocks,
    std::span<const size_t> order,
    const std::shared_ptr<storage::TieredCache>& cache,
    const CpuBlockRunner& run_block
);

Splat run_cpu_single_lod(
    Splat input,
    size_t effective_target,
    size_t min_reduce_size,
    const std::shared_ptr<storage::TieredCache>& cache
);

} // namespace splat_transform::splat
