export module splat_transform.voxel.backend_cpu;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.voxel.grid;
import splat_transform.voxel.voxelize;

namespace splat_transform::voxel {
inline constexpr int32_t BATCH_VOXELS = Grid::Storage::VOXEL_SIDE;
inline constexpr int32_t BATCH_BLOCKS = Grid::Storage::BLOCK_SIDE;

// Match the historical CPU worker's floor/ceil voxel window, including a
// Gaussian whose center lies outside the grid but whose extent overlaps it.
bool voxel_range(
    const Gaussian& gaussian, const Grid& grid, const Eigen::AlignedBox3f& bounds, float resolution,
    Eigen::Vector3i& minimum, Eigen::Vector3i& maximum
) {
    const auto& g = gaussian.values;
    if (!(g[3] > ALPHA_THRESHOLD) ||
        !std::ranges::all_of(std::span(g).first<14>(), [](float value) { return std::isfinite(value); })) {
        return false;
    }
    for (int32_t a = 0; a < 3; ++a) {
        const float low = std::floor((g[a] - g[11 + a] - bounds.min()[a]) / resolution);
        const float high = std::ceil((g[a] + g[11 + a] - bounds.min()[a]) / resolution);
        if (g[11 + a] < 0 || low > grid.size[a] - 1 || high < 0) {
            return false;
        }
        // Clamp in floating point before converting extreme coordinates.
        minimum[a] = static_cast<int32_t>(std::max(0.0f, low));
        maximum[a] = static_cast<int32_t>(std::min(static_cast<float>(grid.size[a] - 1), high));
    }
    return true;
}

void batch_voxel_range(
    const Gaussian& gaussian, const Eigen::AlignedBox3f& bounds, float resolution, const Eigen::Vector3i& origin,
    const Eigen::Vector3i& grid_size, Eigen::Vector3i& minimum, Eigen::Vector3i& maximum
) {
    const auto& g = gaussian.values;
    for (int32_t a = 0; a < 3; ++a) {
        const float low = std::floor((g[a] - g[11 + a] - bounds.min()[a]) / resolution);
        const float high = std::ceil((g[a] + g[11 + a] - bounds.min()[a]) / resolution);
        const float upper = static_cast<float>(std::min(grid_size[a], origin[a] + BATCH_VOXELS) - 1);
        minimum[a] = static_cast<int32_t>(std::max(static_cast<float>(origin[a]), low));
        maximum[a] = static_cast<int32_t>(std::min(upper, high));
    }
}

class CpuBackend final : public Backend {
public:
    std::string_view name() const noexcept override { return "CPU"; }
    bool requires_gpu() const noexcept override { return false; }
    Grid voxelize(
        const PreparedData& data, const Eigen::AlignedBox3f& bounds, float resolution, float cutoff
    ) const override {
        auto grid = make_grid(bounds, resolution);
        Eigen::Vector3i dimensions;
        for (int32_t a = 0; a < 3; ++a) {
            dimensions[a] = (grid.blocks[a] + BATCH_BLOCKS - 1) / BATCH_BLOCKS;
        }
        const size_t batch_count = static_cast<size_t>(dimensions[0]) * dimensions[1] * dimensions[2];
        std::vector<uint32_t> counts(batch_count);
        auto visit_batches = [&](const Gaussian& gaussian, auto&& visit) {
            Eigen::Vector3i minimum, maximum;
            if (!voxel_range(gaussian, grid, bounds, resolution, minimum, maximum)) {
                return;
            }
            for (int32_t z = minimum[2] / BATCH_VOXELS; z <= maximum[2] / BATCH_VOXELS; ++z) {
                for (int32_t y = minimum[1] / BATCH_VOXELS; y <= maximum[1] / BATCH_VOXELS; ++y) {
                    for (int32_t x = minimum[0] / BATCH_VOXELS; x <= maximum[0] / BATCH_VOXELS; ++x) {
                        visit(
                            static_cast<size_t>(x) + static_cast<size_t>(y) * dimensions[0] +
                            static_cast<size_t>(z) * dimensions[0] * dimensions[1]
                        );
                    }
                }
            }
        };
        auto scan_all = [&](auto&& on_row) {
            data.for_each_chunk_parallel(
                storage::PinHint::Streaming,
                [&](size_t, size_t base, std::span<const Gaussian> rows) {
                    if (!data.is_paged() && rows.size() > 4096) {
                        utility::threading::parallel_chunks(rows.size(), 4096, [&](size_t begin, size_t end) {
                            for (size_t i = begin; i < end; ++i) {
                                on_row(base + i, rows[i]);
                            }
                        });
                        return;
                    }
                    for (size_t local = 0; local < rows.size(); ++local) {
                        on_row(base + local, rows[local]);
                    }
                }
            );
        };
        scan_all([&](size_t, const Gaussian& gaussian) {
            visit_batches(gaussian, [&](size_t key) {
                std::atomic_ref(counts[key]).fetch_add(1, std::memory_order_relaxed);
            });
        });
        std::vector<size_t> offsets(batch_count + 1);
        std::vector<uint32_t> active;
        for (size_t i = 0; i < batch_count; ++i) {
            if (counts[i]) {
                active.push_back(static_cast<uint32_t>(i));
            }
            offsets[i + 1] = offsets[i] + counts[i];
        }
        auto indices_reservation = storage::TieredCache::current()->budget().reserve_compute(
            static_cast<uint64_t>(offsets.back()) * sizeof(uint32_t)
        );
        // One packed index array, shared with all evaluation jobs. No per-worker
        // geometry copies, per-bin vectors, or copies of the source's SH data.
        std::vector<uint32_t> indices(offsets.back());
        std::ranges::fill(counts, 0u);
        scan_all([&](size_t i, const Gaussian& gaussian) {
            visit_batches(gaussian, [&](size_t key) {
                const auto position = std::atomic_ref(counts[key]).fetch_add(1, std::memory_order_relaxed);
                indices[offsets[key] + position] = static_cast<uint32_t>(i);
            });
        });
        std::vector<uint32_t>().swap(counts);
        std::vector<Grid::Storage::Masks> masks(active.size());
        const float half = resolution * 0.5f;
        const float sigma_cutoff = static_cast<float>(-std::log1p(-std::min(static_cast<double>(cutoff), 1.0 - 1e-8)));
        auto evaluate_batch = [&](size_t batch, PreparedData::Cursor& cursor) {
            const auto key = active[batch];
            const Eigen::Vector3i origin { static_cast<int32_t>(key % dimensions[0]) * BATCH_VOXELS,
                static_cast<int32_t>(key / dimensions[0] % dimensions[1]) * BATCH_VOXELS,
                static_cast<int32_t>(key / (static_cast<size_t>(dimensions[0]) * dimensions[1])) * BATCH_VOXELS };
            std::array<float, BATCH_VOXELS * BATCH_VOXELS * BATCH_VOXELS> density {};
            auto& result = masks[batch];
            // Atomic scatter order varies; accumulation must not.
            std::ranges::sort(std::span(indices).subspan(offsets[key], offsets[key + 1] - offsets[key]));
            for (size_t candidate = offsets[key]; candidate < offsets[key + 1]; ++candidate) {
                const auto& gaussian = cursor[indices[candidate]];
                const auto& g = gaussian.values;
                Eigen::Vector3i minimum, maximum;
                batch_voxel_range(gaussian, bounds, resolution, origin, grid.size, minimum, maximum);
                const float max_distance = -2 * std::log(ALPHA_THRESHOLD / g[3]);
                const auto metric = PackedMetric::from(gaussian);
                for (int32_t z = minimum[2]; z <= maximum[2]; ++z) {
                    for (int32_t y = minimum[1]; y <= maximum[1]; ++y) {
                        for (int32_t x = minimum[0]; x <= maximum[0]; ++x) {
                            const Eigen::Vector3i local { x - origin[0], y - origin[1], z - origin[2] };
                            const int32_t block =
                                local[0] / 4 + BATCH_BLOCKS * (local[1] / 4 + BATCH_BLOCKS * (local[2] / 4));
                            const uint64_t bit = uint64_t { 1 } << ((x & 3) + (y & 3) * 4 + (z & 3) * 16);
                            if (result[block] & bit) {
                                continue;
                            }
                            const Eigen::Vector3f center =
                                bounds.min() +
                                (Eigen::Vector3f(
                                     static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)
                                 )
                                        .array() +
                                    0.5f)
                                        .matrix() *
                                    resolution;
                            const Eigen::Map<const Eigen::Vector3f> mean(g.data());
                            const Eigen::Vector3f difference = mean.cwiseMax((center.array() - half).matrix())
                                                                   .cwiseMin((center.array() + half).matrix()) -
                                                               mean;
                            const float distance = metric.distance_squared(difference);
                            if (distance > max_distance) {
                                continue;
                            }
                            auto& total = density
                                [local[0] + local[1] * BATCH_VOXELS + local[2] * BATCH_VOXELS * BATCH_VOXELS];
                            total += g[3] * std::exp(-0.5f * distance);
                            if (total >= sigma_cutoff) {
                                result[block] |= bit;
                            }
                        }
                    }
                }
            }
        };
        const uint64_t per_worker_bytes =
            data.is_paged() ? static_cast<uint64_t>(data.paged_gaussians.page_rows()) * sizeof(Gaussian) + 65536 : 0;
        const size_t workers = storage::bounded_page_workers(active.size(), per_worker_bytes);
        if (workers <= 1) {
            PreparedData::Cursor cursor(data);
            for (size_t batch = 0; batch < active.size(); ++batch) {
                evaluate_batch(batch, cursor);
            }
        } else {
            auto& pool = utility::threading::default_pool();
            std::atomic<size_t> next { 0 };
            auto run_worker = [&] {
                PreparedData::Cursor cursor(data);
                for (size_t batch = next.fetch_add(1, std::memory_order_relaxed); batch < active.size();
                    batch = next.fetch_add(1, std::memory_order_relaxed)) {
                    evaluate_batch(batch, cursor);
                }
            };
            utility::threading::TaskGroup<void> tasks(pool, workers - 1);
            for (size_t w = 1; w < workers; ++w) {
                tasks.submit(run_worker);
            }
            run_worker();
            for (size_t w = 0; w < tasks.size(); ++w) {
                tasks.get(w);
            }
        }
        grid.masks.assign_bricks(
            active.size(), [&](size_t i) { return active[i]; },
            [&](size_t i) -> const Grid::Storage::Masks& { return masks[i]; }
        );
        return grid;
    }
    Grid dilate(const Grid& grid, Eigen::Vector3i radius) const override {
        Grid output = grid;
        for (int32_t axis = 0; axis < 3; ++axis) {
            for (int32_t distance = 0; distance < radius[axis]; ++distance) {
                Grid next = output;
                output.masks.for_each_block(0, [&](Eigen::Vector3i p, uint64_t bits) {
                    next.or_mask(
                        p, ((bits & ~face_mask(axis, 3)) << BIT_STRIDES[axis]) |
                               ((bits & ~face_mask(axis, 0)) >> BIT_STRIDES[axis])
                    );
                    if (p[axis] > 0) {
                        --p[axis];
                        next.or_mask(p, (bits & face_mask(axis, 0)) << (3 * BIT_STRIDES[axis]));
                        ++p[axis];
                    }
                    if (p[axis] + 1 < output.blocks[axis]) {
                        ++p[axis];
                        next.or_mask(p, (bits & face_mask(axis, 3)) >> (3 * BIT_STRIDES[axis]));
                    }
                });
                output = std::move(next);
            }
        }
        return output;
    }
};

export std::unique_ptr<Backend> cpu_backend() { return std::make_unique<CpuBackend>(); }
} // namespace splat_transform::voxel
