#pragma once
#include <splat/splat.h>
#include <storage/tiered_cache.h>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>

namespace splat_transform::splat {

std::optional<size_t> recommend_gpu_single_lod_max_rows(
    size_t attr_count,
    uint32_t sh_degree,
    const std::shared_ptr<storage::TieredCache>& cache
) noexcept;

class GpuLodSession {
public:
    ~GpuLodSession();
    GpuLodSession(const GpuLodSession&) = delete;
    GpuLodSession& operator=(const GpuLodSession&) = delete;

    static std::unique_ptr<GpuLodSession> try_create(
        size_t max_rows,
        uint32_t sh_degree,
        const std::shared_ptr<storage::TieredCache>& cache
    ) noexcept;

    size_t load_pruned_splat(const Splat& input, bool sanitize_scales);
    size_t size() const noexcept;
    void reduce_inplace(size_t block_id, size_t target_count, float scale_boost);
    Splat to_splat(std::shared_ptr<storage::TieredCache> cache);

private:
    struct Impl;
    explicit GpuLodSession(std::unique_ptr<Impl> impl) noexcept;
    std::unique_ptr<Impl> impl_;
};

} // namespace splat_transform::splat
