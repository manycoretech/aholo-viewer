#pragma once
#include "backend.h"
#include "compute.h"
#include <spatial/features.h>
#include <storage/tiered_table.h>
#include <concepts>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <vector>

namespace splat_transform::voxel {
inline constexpr float ALPHA_THRESHOLD = 1.0f / 255;
Eigen::Vector3f extents(float opacity, const Eigen::Vector3f& scale, const Eigen::Quaternionf& rotation);
Eigen::Vector3f extents(const splat::Gaussian& gaussian);
Gaussian pack_gaussian(
    const Eigen::Vector3f& mean, float opacity, const Eigen::Quaternionf& rotation, const Eigen::Vector3f& scale,
    Eigen::Vector3f extent
);
struct PackedMetric {
    Eigen::Quaternionf inverse_rotation;
    Eigen::Vector3f inverse_scale;

    static PackedMetric from(const Gaussian& gaussian) noexcept {
        const auto& g = gaussian.values;
        // GPU layout stores wxyz; conjugate negates xyz.
        return { Eigen::Quaternionf(g[4], -g[5], -g[6], -g[7]),
            Eigen::Map<const Eigen::Vector3f>(g.data() + 8).cwiseMax<Eigen::PropagateNaN>(1e-8f).cwiseInverse() };
    }
    float distance_squared(const Eigen::Vector3f& difference) const noexcept {
        return (this->inverse_rotation * difference).cwiseProduct(this->inverse_scale).squaredNorm();
    }
};
float distance_squared(const Gaussian& gaussian, const Eigen::Vector3f& difference);
struct PreparedData {
    // Small inputs stay inline in std::vector<Gaussian> (preserving pointer-identity unit tests);
    // large clouds spill through TieredArray<Gaussian> in 2 MiB pages (0 bytes in std::vector).
    static constexpr size_t INLINE_LIMIT = 16384;
    static constexpr uint32_t PAGE_ROWS = 32768;

    std::vector<Gaussian> gaussians;
    storage::TieredArray<Gaussian> paged_gaussians;
    Eigen::AlignedBox3f scene;
    // Sparse, sorted indices distinguish invalid extents from valid zero extents.
    std::vector<uint32_t> invalid_extents;

    bool is_paged() const noexcept { return this->paged_; }
    size_t size() const noexcept { return this->paged_ ? this->paged_gaussians.size() : this->gaussians.size(); }
    bool empty() const noexcept { return this->size() == 0; }
    size_t chunk_count() const noexcept {
        if (this->empty()) {
            return 0;
        }
        return this->paged_ ? this->paged_gaussians.page_count() : size_t { 1 };
    }

    // Sequential chunk iteration: yields (size_t base_row, std::span<const Gaussian> rows).
    template<std::invocable<size_t, std::span<const Gaussian>> Fn>
    void for_each_chunk(storage::PinHint hint, Fn&& fn) const {
        if (!this->paged_) {
            if (!this->gaussians.empty()) {
                fn(size_t { 0 }, std::span<const Gaussian>(this->gaussians));
            }
            return;
        }
        const size_t pages = this->paged_gaussians.page_count();
        const size_t page_rows = this->paged_gaussians.page_rows();
        for (size_t page = 0; page < pages; ++page) {
            auto lease = this->paged_gaussians.pin_read_page(page, hint);
            fn(page * page_rows, lease.tuples<Gaussian>());
        }
    }

    // Bounded-concurrency chunk iteration: yields (size_t chunk_idx, size_t base_row, std::span<const Gaussian> rows).
    template<std::invocable<size_t, size_t, std::span<const Gaussian>> Fn>
    void for_each_chunk_parallel(storage::PinHint hint, Fn&& fn) const {
        if (!this->paged_) {
            if (!this->gaussians.empty()) {
                fn(size_t { 0 }, size_t { 0 }, std::span<const Gaussian>(this->gaussians));
            }
            return;
        }
        const size_t pages = this->paged_gaussians.page_count();
        const size_t page_rows = this->paged_gaussians.page_rows();
        const uint64_t per_worker_bytes = static_cast<uint64_t>(page_rows) * sizeof(Gaussian);
        splat_transform::detail::parallel_pages(pages, per_worker_bytes, [&](size_t page) {
            auto lease = this->paged_gaussians.pin_read_page(page, hint);
            fn(page, page * page_rows, lease.tuples<Gaussian>());
        });
    }

    // Single-page-cached random-access cursor unifying inline & paged reads.
    class Cursor {
    public:
        explicit Cursor(const PreparedData& data) noexcept : data_(&data) {
            if (data.paged_) {
                this->shift_ = data.paged_gaussians.table().page_shift();
                this->mask_ = data.paged_gaussians.table().page_mask();
            }
        }
        const Gaussian& operator[](size_t index) {
            if (!this->data_->paged_) {
                return this->data_->gaussians[index];
            }
            const size_t page = index >> this->shift_;
            if (page != this->cached_page_) {
                this->lease_ = this->data_->paged_gaussians.pin_read_page(page, storage::PinHint::Streaming);
                this->span_ = this->lease_.tuples<Gaussian>();
                this->cached_page_ = page;
            }
            return this->span_[index & this->mask_];
        }

    private:
        const PreparedData* data_;
        uint32_t shift_ = 0;
        uint32_t mask_ = 0;
        size_t cached_page_ = std::numeric_limits<size_t>::max();
        storage::PartitionReadLease lease_;
        std::span<const Gaussian> span_;
    };

    // Indices must be strictly increasing, as produced by cluster selection.
    void select(std::span<const uint32_t> indices);

private:
    bool paged_ = false;
    friend PreparedData prepare(const splat::Splat& data);
};
PreparedData prepare(const splat::Splat& data);
Eigen::AlignedBox3f align_bounds(Eigen::AlignedBox3f bounds, float resolution);
Grid make_grid(const Eigen::AlignedBox3f& bounds, float resolution);
std::optional<Occupancy> filter_cluster(
    PreparedData& data, const FilterClusterOptions& options, const Eigen::AlignedBox3f& box, const Backend& backend
);
Eigen::AlignedBox3f resolve_box(
    const splat::Splat& data, const Eigen::AlignedBox3f& scene, const Eigen::AlignedBox3f& box,
    const std::optional<DenseBoxOptions>& options
);
} // namespace splat_transform::voxel
