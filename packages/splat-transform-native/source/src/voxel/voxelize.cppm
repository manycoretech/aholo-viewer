module;
#include <cassert>

export module splat_transform.voxel.voxelize;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.splat;
import splat_transform.voxel.grid;

namespace splat_transform::voxel {
export struct Gaussian {
    std::array<float, 16> values {};
};
export struct VoxelBatch {
    uint32_t index_offset;
    uint32_t index_count;
    uint32_t blocks_x;
    uint32_t blocks_y;
    uint32_t blocks_z;
    float min_x;
    float min_y;
    float min_z;
};
export struct CandidateBins {
    std::vector<uint32_t> counts;
    std::vector<uint32_t> offsets;
    std::vector<uint32_t> indices;
};

export inline constexpr float ALPHA_THRESHOLD = 1.0f / 255;

export Eigen::Vector3f extents(float opacity, const Eigen::Vector3f& scale, const Eigen::Quaternionf& rotation) {
    if (opacity <= ALPHA_THRESHOLD) {
        return Eigen::Vector3f::Zero();
    }
    float extend = 3;
    const float aware = std::sqrt(2 * std::log(opacity / ALPHA_THRESHOLD));
    if (std::isfinite(aware)) {
        extend = std::min(extend, aware);
    }
    const Eigen::Vector3f scaled = extend * scale;
    return rotation.toRotationMatrix().cwiseAbs() * scaled;
}

export Eigen::Vector3f extents(const splat::Gaussian& gaussian) {
    return extents(gaussian.opacity, gaussian.scale, gaussian.rotation);
}

export Gaussian pack_gaussian(
    const Eigen::Vector3f& mean, float opacity, const Eigen::Quaternionf& rotation, const Eigen::Vector3f& scale,
    Eigen::Vector3f extent
) {
    Gaussian packed;
    auto& g = packed.values;
    Eigen::Map<Eigen::Vector3f>(g.data()) = mean;
    g[3] = opacity;
    g[4] = rotation.w();
    Eigen::Map<Eigen::Vector3f>(g.data() + 5) = rotation.vec();
    Eigen::Map<Eigen::Vector3f>(g.data() + 8) = scale;
    Eigen::Map<Eigen::Vector3f>(g.data() + 11) = extent;
    return packed;
}

export struct PackedMetric {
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

export float distance_squared(const Gaussian& gaussian, const Eigen::Vector3f& difference) {
    return PackedMetric::from(gaussian).distance_squared(difference);
}

export struct PreparedData {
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
        storage::parallel_pages(pages, per_worker_bytes, [&](size_t page) {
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
    void select(std::span<const uint32_t> indices) {
        assert(std::ranges::adjacent_find(indices, std::ranges::greater_equal {}) == indices.end());
        assert(indices.empty() || indices.back() < this->size());
        this->scene.min().setConstant(std::numeric_limits<float>::infinity());
        this->scene.max().setConstant(-std::numeric_limits<float>::infinity());
        size_t next_invalid = 0, kept_invalid = 0;
        if (!this->paged_) {
            for (size_t i = 0; i < indices.size(); ++i) {
                const auto index = indices[i];
                while (next_invalid < this->invalid_extents.size() && this->invalid_extents[next_invalid] < index) {
                    ++next_invalid;
                }
                const bool valid =
                    next_invalid == this->invalid_extents.size() || this->invalid_extents[next_invalid] != index;
                if (i != index) {
                    this->gaussians[i] = this->gaussians[index];
                }
                if (!valid) {
                    // Read positions advance before writing the compacted sparse list.
                    ++next_invalid;
                    this->invalid_extents[kept_invalid++] = static_cast<uint32_t>(i);
                    continue;
                }
                const auto& g = this->gaussians[i].values;
                for (int32_t a = 0; a < 3; ++a) {
                    this->scene.min()[a] = std::min(this->scene.min()[a], g[a] - g[11 + a]);
                    this->scene.max()[a] = std::max(this->scene.max()[a], g[a] + g[11 + a]);
                }
            }
            this->gaussians.resize(indices.size());
            this->invalid_extents.resize(kept_invalid);
            return;
        }
        storage::TieredArray<Gaussian> compacted(
            indices.size(), storage::ResidencyTier::Warm, this->paged_gaussians.table().cache(), PAGE_ROWS
        );
        const uint32_t src_shift = this->paged_gaussians.table().page_shift();
        const uint32_t src_mask = this->paged_gaussians.table().page_mask();
        const uint32_t dst_shift = compacted.table().page_shift();
        const uint32_t dst_mask = compacted.table().page_mask();
        size_t cached_src_page = std::numeric_limits<size_t>::max();
        size_t cached_dst_page = std::numeric_limits<size_t>::max();
        storage::PartitionReadLease src_lease;
        storage::PartitionWriteLease dst_lease;
        std::span<const Gaussian> src_span;
        std::span<Gaussian> dst_span;
        for (size_t i = 0; i < indices.size(); ++i) {
            const auto index = indices[i];
            while (next_invalid < this->invalid_extents.size() && this->invalid_extents[next_invalid] < index) {
                ++next_invalid;
            }
            const bool valid =
                next_invalid == this->invalid_extents.size() || this->invalid_extents[next_invalid] != index;
            const size_t sp = static_cast<size_t>(index) >> src_shift;
            const size_t so = static_cast<size_t>(index) & src_mask;
            if (sp != cached_src_page) {
                src_lease = this->paged_gaussians.pin_read_page(sp, storage::PinHint::Streaming);
                src_span = src_lease.tuples<Gaussian>();
                cached_src_page = sp;
            }
            const size_t dp = i >> dst_shift;
            const size_t doff = i & dst_mask;
            if (dp != cached_dst_page) {
                dst_lease = compacted.pin_write_page(dp, true, storage::PinHint::Streaming);
                dst_span = dst_lease.tuples<Gaussian>();
                cached_dst_page = dp;
            }
            const Gaussian& value = src_span[so];
            dst_span[doff] = value;
            if (!valid) {
                ++next_invalid;
                this->invalid_extents[kept_invalid++] = static_cast<uint32_t>(i);
                continue;
            }
            const auto& g = value.values;
            for (int32_t a = 0; a < 3; ++a) {
                this->scene.min()[a] = std::min(this->scene.min()[a], g[a] - g[11 + a]);
                this->scene.max()[a] = std::max(this->scene.max()[a], g[a] + g[11 + a]);
            }
        }
        src_lease.reset();
        dst_lease.reset();
        this->paged_gaussians = std::move(compacted);
        this->invalid_extents.resize(kept_invalid);
    }

private:
    bool paged_ = false;
    friend PreparedData prepare(const splat::Splat& data);
};

// One task-owned backend is shared by filtering, generation, and navigation.
// GPU implementations retain their session until the whole operation finishes.
export class Backend {
public:
    virtual ~Backend() = default;
    virtual std::string_view name() const noexcept = 0;
    virtual bool requires_gpu() const noexcept = 0;
    virtual Grid voxelize(
        const PreparedData& data, const Eigen::AlignedBox3f& bounds, float resolution, float cutoff
    ) const = 0;
    virtual Grid dilate(const Grid& grid, Eigen::Vector3i radius) const = 0;
};

struct PrepareMeta {
    Eigen::AlignedBox3f bounds;
    std::vector<uint32_t> invalid;
};

void pack_splat_range(
    const splat::SplatChunkReadView& chunk, size_t local_start, size_t local_count, std::span<Gaussian> dst,
    PrepareMeta& meta
) {
    const auto x = chunk.x(), y = chunk.y(), z = chunk.z(), alpha = chunk.alpha();
    const auto sx = chunk.scale_x(), sy = chunk.scale_y(), sz = chunk.scale_z();
    const auto qx = chunk.quat_x(), qy = chunk.quat_y(), qz = chunk.quat_z(), qw = chunk.quat_w();
    const size_t base = chunk.start_row();
    for (size_t k = 0; k < local_count; ++k) {
        const size_t i = local_start + k;
        const Eigen::Vector3f mean(x[i], y[i], z[i]);
        const Eigen::Vector3f scale(sx[i], sy[i], sz[i]);
        const Eigen::Quaternionf rotation(qw[i], qx[i], qy[i], qz[i]);
        auto extent = extents(alpha[i], scale, rotation);
        if (extent.allFinite()) {
            for (int32_t a = 0; a < 3; ++a) {
                meta.bounds.min()[a] = std::min(meta.bounds.min()[a], mean[a] - extent[a]);
                meta.bounds.max()[a] = std::max(meta.bounds.max()[a], mean[a] + extent[a]);
            }
        } else {
            extent.setZero();
            meta.invalid.push_back(static_cast<uint32_t>(base + i));
        }
        dst[k] = pack_gaussian(mean, alpha[i], rotation, scale, extent);
    }
}

Grid seed_component(
    const Grid& occupied, const Eigen::AlignedBox3f& bounds, float resolution, const Eigen::Vector3f& seed
) {
    Eigen::Vector3i seed_cell;
    for (int32_t a = 0; a < 3; ++a) {
        const float cell = std::max(0.0f, (seed[a] - bounds.min()[a]) / resolution);
        seed_cell[a] = cell < static_cast<float>(occupied.size[a]) ? static_cast<int32_t>(cell) : occupied.size[a] - 1;
    }
    // Find the same Chebyshev shell and z/y/x tie ordering without scanning empty volume.
    if (!occupied.get(seed_cell)) {
        std::array<int32_t, 4> best;
        best.fill(std::numeric_limits<int32_t>::max());
        Eigen::Vector3i nearest = seed_cell;
        occupied.masks.for_each_block(0, [&](Eigen::Vector3i p, uint64_t bits) {
            while (bits) {
                const int32_t bit = std::countr_zero(bits);
                bits &= bits - 1;
                Eigen::Vector3i cell { p[0] * 4 + bit % 4, p[1] * 4 + bit / 4 % 4, p[2] * 4 + bit / 16 };
                std::array<int32_t, 4> order { std::max(
                                                   { std::abs(cell[0] - seed_cell[0]), std::abs(cell[1] - seed_cell[1]),
                                                       std::abs(cell[2] - seed_cell[2]) }
                                               ),
                    cell[2], cell[1], cell[0] };
                if (order < best) {
                    best = order;
                    nearest = cell;
                }
            }
        });
        seed_cell = nearest;
        utility::logger().warn(
            "filterCluster seed is empty; using nearest occupied voxel (", seed_cell[0], ", ", seed_cell[1], ", ",
            seed_cell[2], ')'
        );
    }
    return flood(occupied, { seed_cell });
}

bool tail_overlaps_grid(
    const Gaussian& gaussian, const Grid& grid, const Eigen::AlignedBox3f& bounds, float resolution,
    float min_contribution, bool check_coverage
) {
    const auto& g = gaussian.values;
    if (!(g[3] >= min_contribution)) {
        return false;
    }
    const Eigen::Map<const Eigen::Vector3f> mean(g.data());
    const Eigen::Map<const Eigen::Vector3f> extent(g.data() + 11);
    if (!extent.allFinite()) {
        return false;
    }
    const float block_size = 4.0f * resolution;
    const float hits_needed = check_coverage && extent.maxCoeff() > resolution
                                  ? std::max(1.0f, std::ceil(0.8f * (extent / resolution).prod()))
                                  : 1.0f;
    Eigen::Vector3i lo, hi;
    for (int32_t a = 0; a < 3; ++a) {
        const float low = std::floor((mean[a] - extent[a] - bounds.min()[a]) / block_size);
        const float high = std::floor((mean[a] + extent[a] - bounds.min()[a]) / block_size);
        const float block_count = static_cast<float>(grid.blocks[a]);
        if (low >= block_count || high < 0.0f) {
            return false;
        }
        lo[a] = static_cast<int32_t>(std::max(0.0f, low));
        hi[a] = high < block_count ? static_cast<int32_t>(high) : grid.blocks[a] - 1;
    }
    const auto metric = PackedMetric::from(gaussian);
    size_t hits = 0;
    for (int32_t z = lo.z(); z <= hi.z(); ++z) {
        for (int32_t y = lo.y(); y <= hi.y(); ++y) {
            for (int32_t x = lo.x(); x <= hi.x(); ++x) {
                auto bits = grid.masks.get({ x, y, z });
                while (bits) {
                    const int32_t b = std::countr_zero(bits);
                    bits &= bits - 1;
                    const Eigen::Vector3f difference {
                        bounds.min().x() + x * 4 * resolution + (b % 4 + 0.5f) * resolution - mean.x(),
                        bounds.min().y() + y * 4 * resolution + (b / 4 % 4 + 0.5f) * resolution - mean.y(),
                        bounds.min().z() + z * 4 * resolution + (b / 16 + 0.5f) * resolution - mean.z()
                    };
                    const float d2 = metric.distance_squared(difference);
                    if (g[3] * std::exp(-0.5f * d2) >= min_contribution && ++hits >= hits_needed) {
                        return true;
                    }
                }
            }
        }
    }
    return false;
}

bool test_packed_gaussian(
    const Gaussian& gaussian, const Grid& grid, const Eigen::AlignedBox3f& bounds, float resolution,
    float min_contribution, bool check_coverage, const Eigen::Vector3f& grid_size
) {
    const Eigen::Map<const Eigen::Vector3f> mean(gaussian.values.data());
    if (!mean.allFinite()) {
        return false;
    }
    const Eigen::Vector3f cell = (mean - bounds.min()) / resolution;
    if ((cell.array() >= 0.0f).all() && (cell.array() < grid_size.array()).all() && grid.get(cell.cast<int32_t>())) {
        return true;
    }
    return tail_overlaps_grid(gaussian, grid, bounds, resolution, min_contribution, check_coverage);
}

std::vector<uint32_t> select_component_splat(
    const splat::Splat& data, const Grid& grid, const Eigen::AlignedBox3f& bounds, float resolution,
    float min_contribution, bool check_coverage
) {
    const Eigen::Vector3f grid_size = grid.size.cast<float>();
    const size_t pages = data.page_count();
    std::vector<std::vector<uint32_t>> per_page(pages);
    const uint64_t per_worker_bytes = static_cast<uint64_t>(splat::Splat::PAGE_ROWS) * 44;
    storage::parallel_pages(pages, per_worker_bytes, [&](size_t page) {
        auto hot = data.pin_read_chunk(page, splat::ColHot, storage::PinHint::Streaming);
        std::optional<splat::SplatChunkReadView> shape;
        const auto x = hot.x(), y = hot.y(), z = hot.z(), alpha = hot.alpha();
        const size_t base = hot.start_row();
        auto& out = per_page[page];
        for (size_t i = 0; i < hot.count(); ++i) {
            const Eigen::Vector3f mean(x[i], y[i], z[i]);
            if (!mean.allFinite()) {
                continue;
            }
            const Eigen::Vector3f cell = (mean - bounds.min()) / resolution;
            if ((cell.array() >= 0.0f).all() && (cell.array() < grid_size.array()).all() &&
                grid.get(cell.cast<int32_t>())) {
                out.push_back(static_cast<uint32_t>(base + i));
                continue;
            }
            if (!(alpha[i] >= min_contribution)) {
                continue;
            }
            if (!shape) {
                shape.emplace(data.pin_read_chunk(page, splat::ColShape, storage::PinHint::Streaming));
            }
            const Eigen::Vector3f scale(shape->scale_x()[i], shape->scale_y()[i], shape->scale_z()[i]);
            const Eigen::Quaternionf rotation(
                shape->quat_w()[i], shape->quat_x()[i], shape->quat_y()[i], shape->quat_z()[i]
            );
            // The user's contribution threshold can be below the voxelizer's opacity floor.
            const Gaussian packed = pack_gaussian(
                mean, alpha[i], rotation, scale, rotation.toRotationMatrix().cwiseAbs() * (3.0f * scale)
            );
            if (tail_overlaps_grid(packed, grid, bounds, resolution, min_contribution, check_coverage)) {
                out.push_back(static_cast<uint32_t>(base + i));
            }
        }
    });
    return storage::merge_page_selections(per_page);
}

std::vector<uint32_t> select_component_prepared(
    const PreparedData& prepared, const Grid& grid, const Eigen::AlignedBox3f& bounds, float resolution,
    float min_contribution, bool check_coverage
) {
    const Eigen::Vector3f grid_size = grid.size.cast<float>();
    std::vector<std::vector<uint32_t>> per_chunk(prepared.chunk_count());
    prepared.for_each_chunk_parallel(
        storage::PinHint::Streaming,
        [&](size_t chunk_idx, size_t base, std::span<const Gaussian> rows) {
            auto& out = per_chunk[chunk_idx];
            for (size_t i = 0; i < rows.size(); ++i) {
                if (test_packed_gaussian(
                        rows[i], grid, bounds, resolution, min_contribution, check_coverage, grid_size
                    )) {
                    out.push_back(static_cast<uint32_t>(base + i));
                }
            }
        }
    );
    return storage::merge_page_selections(per_chunk);
}

export PreparedData prepare(const splat::Splat& data) {
    PreparedData output;
    output.scene.min().setConstant(std::numeric_limits<float>::infinity());
    output.scene.max().setConstant(-std::numeric_limits<float>::infinity());
    const size_t total_rows = data.size();
    if (!total_rows) {
        return output;
    }
    const size_t splat_pages = data.page_count();
    std::vector<PrepareMeta> metas(splat_pages);
    if (total_rows <= PreparedData::INLINE_LIMIT) {
        output.paged_ = false;
        output.gaussians.resize(total_rows);
        for (size_t page = 0; page < splat_pages; ++page) {
            auto& meta = metas[page];
            meta.bounds.min().setConstant(std::numeric_limits<float>::infinity());
            meta.bounds.max().setConstant(-std::numeric_limits<float>::infinity());
            auto chunk = data.pin_read_chunk(page, splat::ColGeometry, storage::PinHint::Streaming);
            pack_splat_range(
                chunk, 0, chunk.count(), std::span(output.gaussians).subspan(chunk.start_row(), chunk.count()), meta
            );
        }
    } else {
        static_assert(splat::Splat::PAGE_ROWS % PreparedData::PAGE_ROWS == 0);
        constexpr size_t SUB_PAGES = splat::Splat::PAGE_ROWS / PreparedData::PAGE_ROWS;
        output.paged_ = true;
        output.paged_gaussians = storage::TieredArray<Gaussian>(
            total_rows, storage::ResidencyTier::Warm, nullptr, PreparedData::PAGE_ROWS
        );
        // Each worker pins 1 Splat ColGeometry page (2.75 MiB) + 1 output page (2 MiB) = 4.75 MiB.
        const uint64_t per_worker_bytes =
            static_cast<uint64_t>(splat::Splat::PAGE_ROWS) * 44 +
            static_cast<uint64_t>(PreparedData::PAGE_ROWS) * sizeof(Gaussian);
        storage::parallel_pages(splat_pages, per_worker_bytes, [&](size_t page) {
            auto& meta = metas[page];
            meta.bounds.min().setConstant(std::numeric_limits<float>::infinity());
            meta.bounds.max().setConstant(-std::numeric_limits<float>::infinity());
            auto chunk = data.pin_read_chunk(page, splat::ColGeometry, storage::PinHint::Streaming);
            for (size_t sub = 0; sub < SUB_PAGES; ++sub) {
                const size_t local_start = sub * PreparedData::PAGE_ROWS;
                if (local_start >= chunk.count()) {
                    break;
                }
                const size_t local_count = std::min<size_t>(PreparedData::PAGE_ROWS, chunk.count() - local_start);
                auto out_lease = output.paged_gaussians.pin_write_page(
                    page * SUB_PAGES + sub, true, storage::PinHint::Streaming
                );
                pack_splat_range(chunk, local_start, local_count, out_lease.tuples<Gaussian>(), meta);
            }
        });
    }
    for (const auto& meta : metas) {
        output.scene.extend(meta.bounds);
        output.invalid_extents.append_range(meta.invalid);
    }
    return output;
}

export Eigen::AlignedBox3f align_bounds(Eigen::AlignedBox3f bounds, float resolution) {
    const float block_size = resolution * 4;
    for (int32_t a = 0; a < 3; ++a) {
        bounds.min()[a] = std::floor(bounds.min()[a] / block_size) * block_size;
        bounds.max()[a] = std::ceil(bounds.max()[a] / block_size) * block_size;
    }
    return bounds;
}

export Grid make_grid(const Eigen::AlignedBox3f& bounds, float resolution) {
    constexpr int64_t MAX_AXIS_VOXELS = int64_t { 0x1fffff } * 4;
    Eigen::Vector3i dimensions;
    for (int32_t a = 0; a < 3; ++a) {
        const double voxels =
            (static_cast<double>(bounds.max()[a]) - static_cast<double>(bounds.min()[a])) / resolution;
        if (!std::isfinite(voxels) || voxels > static_cast<double>(MAX_AXIS_VOXELS)) {
            throw std::runtime_error("Voxel grid exceeds the 21-bit block limit");
        }
        dimensions[a] = static_cast<int32_t>(std::max<int64_t>(4, std::llround(voxels)));
    }
    return Grid(dimensions);
}

export Eigen::AlignedBox3f resolve_box(
    const splat::Splat& data, const Eigen::AlignedBox3f& scene, const Eigen::AlignedBox3f& box,
    const std::optional<DenseBoxOptions>& options
) {
    if (!options || data.size() == 0) {
        return box;
    }
    const auto center = splat::bounds(data);
    float inflation = 0, center_volume = 1, scene_volume = 1;
    for (int32_t a = 0; a < 3; ++a) {
        const float c = std::max(0.0f, center.max()[a] - center.min()[a]),
                    s = std::max(0.0f, scene.max()[a] - scene.min()[a]);
        inflation = std::max(inflation, s / std::max(c, 1e-6f));
        center_volume *= c;
        scene_volume *= s;
    }
    if (inflation < options->minimum_axis_inflation &&
        scene_volume / std::max(center_volume, 1e-6f) < options->minimum_volume_inflation) {
        return box;
    }
    auto dense = splat::dense_bounds(data, 1 - options->target_center_keep_ratio);
    for (int32_t a = 0; a < 3; ++a) {
        dense.min()[a] = std::max(dense.min()[a], box.min()[a]);
        dense.max()[a] = std::min(dense.max()[a], box.max()[a]);
        if (dense.min()[a] >= dense.max()[a]) {
            return box;
        }
    }
    size_t kept = 0;
    for (size_t page = 0; page < data.page_count(); ++page) {
        auto chunk = data.pin_read_chunk(page, splat::ColHot, storage::PinHint::Streaming);
        const auto x = chunk.x(), y = chunk.y(), z = chunk.z();
        for (size_t i = 0; i < chunk.count(); ++i) {
            kept += x[i] >= dense.min()[0] && x[i] <= dense.max()[0] && y[i] >= dense.min()[1] &&
                    y[i] <= dense.max()[1] && z[i] >= dense.min()[2] && z[i] <= dense.max()[2];
        }
    }
    if (static_cast<float>(kept) / data.size() < options->minimum_center_keep_ratio) {
        return box;
    }
    utility::logger().info(
        "autoDenseBox: applied, kept ", kept, '/', data.size(), " centers (",
        utility::fixed(static_cast<float>(kept) / data.size() * 100), "%)"
    );
    return dense;
}

export void navigate(
    Grid& grid, Eigen::AlignedBox3f& bounds, float resolution, const Navigation& options, const Backend& backend
) {
    auto& logger = utility::logger();
    auto seed_cell = [&] {
        Eigen::Vector3i p = Eigen::Vector3i::Zero();
        for (int32_t a = 0; a < 3; ++a) {
            p[a] = static_cast<int32_t>(std::floor(((*options.seed)[a] - bounds.min()[a]) / resolution));
        }
        return p;
    };
    if (options.exterior_radius != 0 && options.seed) {
        auto elapsed = logger.time("Fill exterior");
        const int32_t radius = static_cast<int32_t>(std::ceil(options.exterior_radius / resolution));
        const auto seed = seed_cell();
        const auto blocked = backend.dilate(grid, { radius, radius, radius });
        auto outside = flood(blocked.inverted(), {}, true);
        if (grid.contains(seed) && !outside.get(seed)) {
            grid = unite(grid, backend.dilate(outside, { radius, radius, radius }));
            crop_grid(grid, bounds, resolution, true, 1);
        } else {
            logger.info(
                grid.contains(seed) ? "fillExteriorMap: seed reachable from outside, skipping"
                                    : "fillExteriorMap: seed outside grid bounds, skipping exterior fill"
            );
        }
    }
    if (options.floor_fill) {
        auto elapsed = logger.time("Fill floor");
        const int32_t radius = static_cast<int32_t>(std::ceil(options.floor_dilation / resolution));
        auto blocked = backend.dilate(grid, { radius, 0, radius });
        Grid found(grid.size);
        for (int32_t z = 0; z < grid.size[2]; ++z) {
            for (int32_t x = 0; x < grid.size[0]; ++x) {
                for (int32_t y = 0; y < grid.size[1] && !blocked.get({ x, y, z }); ++y) {
                    found.set({ x, y, z });
                }
            }
        }
        grid = unite(grid, backend.dilate(found, { radius, 0, radius }));
    }
    if (options.capsule_height > 0 && options.seed) {
        auto elapsed = logger.time("Carve nav");
        const int32_t rx = static_cast<int32_t>(std::ceil(options.capsule_radius / resolution)),
                      ry = static_cast<int32_t>(std::ceil(options.capsule_height * 0.5f / resolution));
        auto seed = seed_cell();
        if (!grid.contains(seed)) {
            logger.warn(
                "carve: seed (", (*options.seed)[0], ", ", (*options.seed)[1], ", ", (*options.seed)[2],
                ") outside grid, skipping"
            );
            return;
        }
        auto allowed = backend.dilate(grid, { rx, ry, rx }).inverted();
        auto start = nearest_cell(allowed, seed, std::max(rx, ry) * 2);
        if (!start) {
            logger.warn("carve: no navigable voxel near seed, skipping");
            return;
        }
        auto reachable = backend.dilate(flood(allowed, { *start }), { rx, ry, rx });
        if (reachable.voxel_count() == 0) {
            logger.warn("carve: no navigable cells remain, returning empty result");
            grid = Grid();
            bounds.max() = bounds.min();
            return;
        }
        crop_grid(reachable, bounds, resolution, false, 1);
        grid = reachable.inverted();
    }
}

export std::vector<uint32_t> filter_indices(
    const splat::Splat& data, const Occupancy& occupancy, float min_contribution, bool cluster
) {
    if (occupancy.grid().masks.empty() || !data.size()) {
        return {};
    }
    if (cluster) {
        const auto component =
            seed_component(occupancy.grid(), occupancy.bounds, occupancy.spec.voxel_resolution, Eigen::Vector3f::Zero());
        return select_component_splat(
            data, component, occupancy.bounds, occupancy.spec.voxel_resolution, min_contribution, true
        );
    }
    return select_component_splat(
        data, occupancy.grid(), occupancy.bounds, occupancy.spec.voxel_resolution, min_contribution, false
    );
}

export std::optional<Occupancy> filter_cluster(
    PreparedData& prepared, const FilterClusterOptions& options, const Eigen::AlignedBox3f& box, const Backend& backend
) {
    auto& logger = utility::logger();
    const float resolution = options.voxel_resolution, cutoff = options.opacity_cutoff,
                contribution = options.min_contribution;
    const auto count = prepared.size();
    if (!count) {
        return {};
    }
    auto bounds = align_bounds(prepared.scene, resolution);
    const Eigen::Vector3f seed = options.seed.value_or(Eigen::Vector3f::Zero());
    for (int32_t a = 0; a < 3; ++a) {
        bounds.min()[a] = std::max(bounds.min()[a], box.min()[a]);
        bounds.max()[a] = std::min(bounds.max()[a], box.max()[a]);
    }
    bounds = align_bounds(bounds, resolution);
    for (int32_t a = 0; a < 3; ++a) {
        if (bounds.min()[a] >= bounds.max()[a]) {
            logger.warn("filterCluster: box does not overlap scene bounds, returning empty data");
            prepared.select({});
            return {};
        }
        if (bounds.max()[a] - bounds.min()[a] > 4096 * resolution) {
            const float half = 2048 * resolution,
                        center = std::clamp(seed[a], bounds.min()[a] + half, bounds.max()[a] - half);
            bounds.min()[a] = center - half;
            bounds.max()[a] = center + half;
        }
    }
    const GridSpec spec { resolution, cutoff };
    auto occupied = backend.voxelize(prepared, bounds, resolution, cutoff);
    const bool covers_input = bounds.contains(prepared.scene);
    const auto take_grid = [&]() -> std::optional<Occupancy> {
        if (covers_input) {
            return Occupancy { std::move(occupied), bounds, spec };
        }
        return std::nullopt;
    };
    if (!occupied.voxel_count()) {
        logger.warn("filterCluster: no occupied voxels, returning empty data");
        prepared.select({});
        return take_grid();
    }
    auto cluster = seed_component(occupied, bounds, resolution, seed);
    if (cluster.voxel_count() == occupied.voxel_count()) {
        logger.info("filterCluster: all occupied voxels are connected, no filtering needed");
        return take_grid();
    }
    auto select = [&](const Grid& component) {
        return select_component_prepared(prepared, component, bounds, resolution, contribution, true);
    };
    auto chosen = select(cluster);
    if (!options.seed && static_cast<float>(chosen.size()) / count < 0.3f) {
        Grid processed = cluster;
        std::vector<Grid> candidates;
        for (auto index : occupied.active_blocks()) {
            auto remaining = occupied.mask(index) & ~processed.mask(index);
            while (remaining) {
                const int32_t bit = std::countr_zero(remaining);
                const auto p = occupied.block_point(index);
                auto component =
                    flood(occupied, { { p[0] * 4 + bit % 4, p[1] * 4 + bit / 4 % 4, p[2] * 4 + bit / 16 } });
                processed = unite(processed, component);
                candidates.push_back(std::move(component));
                std::ranges::stable_sort(candidates, std::ranges::greater {}, &Grid::voxel_count);
                if (candidates.size() > 5) {
                    candidates.pop_back();
                }
                remaining &= ~processed.mask(index);
            }
        }
        for (const auto& candidate : candidates) {
            auto indices = select(candidate);
            if (indices.size() > chosen.size()) {
                chosen = std::move(indices);
            }
        }
    }
    logger.info("filterCluster: kept ", chosen.size(), " / ", count, " gaussians");
    prepared.select(chosen);
    return take_grid();
}
} // namespace splat_transform::voxel
