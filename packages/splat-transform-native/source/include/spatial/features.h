#pragma once
#include <splat/splat.h>
#include <storage/schema.h>
#include <storage/tiered_cache.h>
#include <utility/parallel.h>
#include <algorithm>
#include <array>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <vector>

namespace splat_transform::detail {
inline size_t bounded_page_workers(
    size_t work_items, uint64_t per_worker_bytes, const std::shared_ptr<storage::TieredCache>& cache = {}
) {
    if (work_items <= 1) {
        return work_items;
    }
    const auto active_cache = cache ? cache : storage::TieredCache::current();
    const size_t max_workers = std::min(work_items, utility::threading::default_pool().thread_count());
    return std::max<size_t>(
        1,
        static_cast<size_t>(active_cache->budget().recommended_concurrency(
            per_worker_bytes, static_cast<uint32_t>(max_workers)
        ))
    );
}

template<std::invocable<size_t> Fn>
void parallel_pages(
    size_t page_count, uint64_t per_worker_bytes, Fn&& fn, const std::shared_ptr<storage::TieredCache>& cache = {}
) {
    if (page_count == 0) {
        return;
    }
    const size_t workers = bounded_page_workers(page_count, per_worker_bytes, cache);
    utility::threading::parallel_chunks(
        page_count, 1,
        [&](size_t begin, size_t end) {
            for (size_t page = begin; page < end; ++page) {
                fn(page);
            }
        },
        workers
    );
}

inline std::vector<uint32_t> merge_page_selections(std::vector<std::vector<uint32_t>>& per_page) {
    if (per_page.size() == 1) {
        return std::move(per_page.front());
    }
    size_t total = 0;
    for (const auto& chunk : per_page) {
        total += chunk.size();
    }
    std::vector<uint32_t> selected;
    selected.reserve(total);
    for (auto& chunk : per_page) {
        selected.insert(selected.end(), chunk.begin(), chunk.end());
        std::vector<uint32_t>().swap(chunk);
    }
    return selected;
}
} // namespace splat_transform::detail

namespace splat_transform::spatial {

// Borrow paged SH records without copying their coefficient storage.
// The feature permutation preserves the existing clustering arithmetic order.
class FeatureView {
public:
    class ChunkLease {
    public:
        ChunkLease() = default;
        ChunkLease(splat::SplatChunkReadView chunk, const std::array<uint8_t, splat::SH_COUNTS.back()>& perm) noexcept
            : chunk_(std::move(chunk)), perm_(perm) {}

        size_t start_row() const noexcept { return this->chunk_.start_row(); }
        size_t rows() const noexcept { return this->chunk_.count(); }

        float operator()(size_t local_row, size_t feature) const noexcept {
            return this->chunk_.sh_row(local_row)[this->perm_[feature]];
        }

        std::span<const float> sh_row(size_t local_row) const noexcept {
            return this->chunk_.sh_row(local_row);
        }

    private:
        splat::SplatChunkReadView chunk_;
        std::array<uint8_t, splat::SH_COUNTS.back()> perm_ {};
    };

    explicit FeatureView(const splat::Splat& points, uint32_t max_sh_degree = splat::MAX_SH_DEGREE)
        : points_(&points),
          rows_(points.size()),
          dimensions_(splat::SH_COUNTS[std::min({ points.sh_degree, max_sh_degree, splat::MAX_SH_DEGREE })]) {
        const auto coefficients = this->dimensions_ / 3;
        for (size_t c = 0; c < 3; ++c) {
            for (size_t j = 0; j < coefficients; ++j) {
                // In SplatChunkReadView::sh_row, DC RGB is separate so higher-order SH starts at 0.
                this->perm_[c * coefficients + j] = static_cast<uint8_t>(j * 3 + c);
            }
        }
    }
    FeatureView(const splat::Splat&&, uint32_t = splat::MAX_SH_DEGREE) = delete;

    size_t rows() const noexcept { return this->rows_; }
    size_t dimensions() const noexcept { return this->dimensions_; }
    size_t page_count() const noexcept { return this->points_ ? this->points_->page_count() : 0; }
    const std::array<uint8_t, splat::SH_COUNTS.back()>& permutation() const noexcept { return this->perm_; }

    ChunkLease pin_chunk(size_t page_index, storage::PinHint hint = storage::PinHint::Normal) const {
        const uint32_t mask = this->dimensions_ ? splat::ColSH : splat::ColNone;
        return ChunkLease(this->points_->pin_read_chunk(page_index, mask, hint), this->perm_);
    }

private:
    const splat::Splat* points_ = nullptr;
    size_t rows_ = 0;
    size_t dimensions_ = 0;
    std::array<uint8_t, splat::SH_COUNTS.back()> perm_ {};
};
} // namespace splat_transform::spatial
