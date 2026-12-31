export module splat_transform.spatial.clustering;

import std;
import splat_transform.third_party.eigen;
import splat_transform.third_party.unordered_dense;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.gpu;
import splat_transform.splat;
import splat_transform.spatial.core;
import splat_transform.spatial.cluster_gpu;
import splat_transform.spatial.emeans_gpu;

namespace splat_transform::spatial {

Clustering point_palette(FeatureView points) {
    const size_t rows = points.rows();
    const size_t dims = points.dimensions();
    Clustering result {
        decltype(Clustering::centroids)(static_cast<Eigen::Index>(rows), static_cast<Eigen::Index>(dims)),
        std::vector<uint32_t>(rows)
    };
    for (size_t page = 0; page < points.page_count(); ++page) {
        auto chunk = points.pin_chunk(page, storage::PinHint::Streaming);
        const size_t base = chunk.start_row();
        for (size_t local = 0; local < chunk.rows(); ++local) {
            auto dst = result.centroids.row(static_cast<Eigen::Index>(base + local));
            for (size_t column = 0; column < dims; ++column) {
                dst[static_cast<Eigen::Index>(column)] = chunk(local, column);
            }
        }
    }
    std::ranges::iota(result.labels, 0u);
    return result;
}

void copy_points_sorted(
    FeatureView points, std::span<std::pair<size_t, size_t>> row_to_entry,
    Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>& centers
) {
    std::ranges::sort(row_to_entry, {}, &std::pair<size_t, size_t>::first);
    const size_t dims = points.dimensions();
    size_t cached_page = std::numeric_limits<size_t>::max();
    FeatureView::ChunkLease lease;
    for (const auto& [row, entry] : row_to_entry) {
        const size_t page = row >> splat::Splat::PAGE_SHIFT;
        const size_t local = row & splat::Splat::PAGE_MASK;
        if (page != cached_page) {
            lease = points.pin_chunk(page, storage::PinHint::Streaming);
            cached_page = page;
        }
        auto dst = centers.row(static_cast<Eigen::Index>(entry));
        for (size_t column = 0; column < dims; ++column) {
            dst[static_cast<Eigen::Index>(column)] = lease(local, column);
        }
    }
}

export Clustering k_means(FeatureView points, size_t count, size_t iterations = 10) {
    const auto rows = points.rows();
    const auto dims = points.dimensions();
    if (!rows || !count || rows < count) {
        return point_palette(points);
    }
    auto cache = storage::TieredCache::current();
    auto labels_reservation = cache->budget().reserve_compute(
        static_cast<uint64_t>(rows) * sizeof(uint32_t) + static_cast<uint64_t>(count) * dims * sizeof(float)
    );
    Clustering result {
        decltype(Clustering::centroids)(static_cast<Eigen::Index>(count), static_cast<Eigen::Index>(dims)),
        std::vector<uint32_t>(rows)
    };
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
    const uint64_t page_bytes = static_cast<uint64_t>(splat::Splat::PAGE_ROWS) * std::max(1uz, dims) * sizeof(float);
    const uint64_t per_partial_bytes =
        static_cast<uint64_t>(count) * dims * sizeof(float) + static_cast<uint64_t>(count) * sizeof(size_t);
    const size_t max_threads = std::min(rows, pool.thread_count());
    const size_t threads = std::max(
        1uz,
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
    const size_t max_batch_rows = std::min(MAX_CLUSTER_BATCH_ROWS, (per_thread + 127) / 128 * 128);
    auto setup_time = utility::logger().time("kmeans setup");
    ClusterSession session(points, count, max_batch_rows);
    setup_time.finish();
    const auto& perm = points.permutation();
    for (size_t step = 0; step < iterations; ++step) {
        utility::logger().info("kmeans iteration ", step + 1);
        for (auto& part : partials) {
            std::ranges::fill(part.sums, 0.0f);
            std::ranges::fill(part.counts, 0uz);
        }
        auto assign_time = utility::logger().time("kmeans assign");
        const size_t estimated_slices = (rows + max_batch_rows - 1) / std::max(1uz, max_batch_rows);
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

export std::vector<float> sh_palette_weights(const splat::Splat& data) {
    std::vector<float> weights(data.size());
    double total = 0;
    for (size_t page = 0; page < data.page_count(); ++page) {
        auto chunk = data.pin_read_chunk(page, splat::ColGeometry, storage::PinHint::Streaming);
        const auto alpha = chunk.alpha();
        const auto sx = chunk.scale_x();
        const auto sy = chunk.scale_y();
        const auto sz = chunk.scale_z();
        const size_t base = chunk.start_row();
        for (size_t i = 0; i < chunk.count(); ++i) {
            const double largest = std::max(sx[i], sy[i]);
            const double other = std::max(std::min(sx[i], sy[i]), sz[i]);
            const double area = std::max(0.0, largest) * std::max(0.0, other);
            const float weight = static_cast<float>(std::clamp(alpha[i], 0.0f, 1.0f) * std::sqrt(std::sqrt(area)));
            weights[base + i] = std::isfinite(weight) ? weight : 0.0f;
            total += weights[base + i];
        }
    }
    if (total > 0) {
        const double normalize = static_cast<double>(weights.size()) / total;
        for (auto& weight : weights) {
            weight = static_cast<float>(weight * normalize);
        }
    } else {
        std::ranges::fill(weights, 1.0f);
    }
    return weights;
}

using Centers = decltype(Clustering::centroids);
inline constexpr size_t PALETTE_ROW = 64;

double random_unit() {
    auto& engine = utility::default_random();
    return (static_cast<double>(engine()) + 0.5) / (static_cast<double>(engine.max()) + 1.0);
}

double color_error(
    FeatureView points, const Clustering& palette, std::span<const float> weights, std::vector<double>& center_errors
) {
    double weighted_error = 0;
    double total = 0;
    const size_t dims = points.dimensions();
    const auto& perm = points.permutation();
    center_errors.assign(static_cast<size_t>(palette.centroids.rows()), 0.0);
    // Pin one ColdSH page at a time with PinHint::Streaming, parallelize distances inside
    // the page, then sum in input order for deterministic RMS and growth ranking.
    std::vector<double> errors(std::min(points.rows(), splat::Splat::PAGE_ROWS));
    for (size_t page = 0; page < points.page_count(); ++page) {
        auto chunk = points.pin_chunk(page, storage::PinHint::Streaming);
        const size_t base = chunk.start_row();
        const size_t count = chunk.rows();
        const size_t grain = count > 8192 && utility::threading::default_pool().thread_count() > 1 ? 8192 : count;
        utility::threading::parallel_chunks(count, grain, [&](size_t begin, size_t end) {
            for (size_t i = begin; i < end; ++i) {
                const size_t row = base + i;
                const float* center = palette.centroids.row(static_cast<Eigen::Index>(palette.labels[row])).data();
                const auto sh = chunk.sh_row(i);
                double error = 0;
                for (size_t column = 0; column < dims; ++column) {
                    const double delta = static_cast<double>(sh[perm[column]]) - center[column];
                    error += delta * delta;
                }
                errors[i] = weights[row] * error;
            }
        });
        for (size_t i = 0; i < count; ++i) {
            const size_t row = base + i;
            weighted_error += errors[i];
            total += weights[row];
            if (weights[row] > 0) {
                center_errors[palette.labels[row]] += errors[i];
            }
        }
    }
    return 255 * std::sqrt(weighted_error / (total * 12 * std::numbers::pi));
}

size_t batch_size(size_t points, size_t count, size_t dimensions, size_t epochs) {
    const bool quality = dimensions <= 16;
    const double estimate = (quality ? 0.00439175 : 0.035134) * std::pow(count, 0.134749) * std::pow(points, 0.876473) *
                            std::pow(epochs, 0.813344);
    auto round_power = [](double value) {
        return static_cast<size_t>(std::exp2(std::round(std::log2(std::max(1.0, value)))));
    };
    return std::min(round_power(estimate), quality ? points / 2 : round_power(static_cast<double>(points) / 2.0));
}

std::vector<EmeansGpu::Split> choose_splits(std::span<const float> usage) {
    const double threshold =
        0.1 * std::ranges::fold_left(usage, 0.0, std::plus {}) / static_cast<double>(usage.size());
    std::vector<size_t> targets;
    std::vector<std::pair<double, size_t>> donors;
    for (const auto [entry, u] : std::views::enumerate(usage)) {
        if (u < threshold) {
            targets.push_back(static_cast<size_t>(entry));
        } else if (u > 0) {
            donors.emplace_back(std::log(u) - std::log(-std::log(random_unit())), static_cast<size_t>(entry));
        }
    }
    const size_t pairs = std::min(targets.size(), donors.size());
    std::ranges::partial_sort(donors, donors.begin() + static_cast<ptrdiff_t>(pairs), std::greater {});
    std::vector<EmeansGpu::Split> splits(pairs);
    for (auto&& [split, donor, target] : std::views::zip(splits, donors, targets)) {
        split = { static_cast<uint32_t>(donor.second), static_cast<uint32_t>(target) };
    }
    return splits;
}

struct Probe {
    size_t count;
    double error;
};

struct Trainer {
    FeatureView points;
    std::span<const float> weights;
    std::span<const uint32_t> order;
    EmeansGpu& session;

    Centers seed(size_t count) const {
        Centers centers(static_cast<Eigen::Index>(count), static_cast<Eigen::Index>(this->points.dimensions()));
        const size_t start =
            std::uniform_int_distribution<size_t>(0, this->order.size() - 1)(utility::default_random());
        std::vector<std::pair<size_t, size_t>> targets;
        targets.reserve(count);
        for (size_t entry = 0; entry < count; ++entry) {
            targets.emplace_back(this->order[(start + entry) % this->order.size()], entry);
        }
        copy_points_sorted(this->points, targets, centers);
        return centers;
    }

    Clustering train(const Centers& centers, size_t epochs) const {
        const size_t count = static_cast<size_t>(centers.rows()), rows = this->points.rows();
        const size_t batch = batch_size(rows, count, this->points.dimensions(), epochs);
        const size_t steps = epochs * ((rows + batch - 1) / batch);
        const double initial = std::clamp(
            0.8244 * std::pow(count, -0.4617) * std::pow(batch, 0.9003) * std::pow(rows, -0.4498) *
                std::pow(epochs, -0.1057),
            1e-4, 1.0
        );
        this->session.begin(centers);
        std::vector<float> usage(count);
        size_t step = 0;
        for (size_t epoch = 0; epoch < epochs; ++epoch) {
            const bool closing = epoch + 1 == epochs;
            const size_t start = std::uniform_int_distribution<size_t>(0, rows - 1)(utility::default_random());
            for (size_t begin = 0; begin < rows; begin += batch) {
                const size_t length = std::min(batch, rows - begin);
                const size_t first = (start + begin) % rows;
                const float alpha = static_cast<float>(
                    initial * (0.55 + 0.45 * std::cos(std::numbers::pi * static_cast<double>(step) / static_cast<double>(steps)))
                );
                this->session.batch(first, length, alpha, closing);
                if (++step % 5 == 0) {
                    this->session.revive(usage, choose_splits);
                }
            }
        }
        return this->session.finish();
    }

    Centers grow(Clustering&& previous, size_t next, std::span<const double> errors) const {
        auto centers = std::move(previous.centroids);
        const size_t count = static_cast<size_t>(centers.rows());
        std::vector<double> keys(count, -std::numeric_limits<double>::infinity());
        std::vector<size_t> samples(count), entries(count);
        for (size_t row = 0; row < this->points.rows(); ++row) {
            const auto entry = previous.labels[row];
            const auto weight = this->weights[row];
            if (weight <= 0) {
                continue;
            }
            const double key = std::log(random_unit()) / weight;
            if (key > keys[entry]) {
                samples[entry] = row;
                keys[entry] = key;
            }
        }
        std::ranges::iota(entries, 0uz);
        std::ranges::sort(entries, std::greater {}, [&](size_t entry) { return errors[entry]; });
        centers.conservativeResize(static_cast<Eigen::Index>(next), Eigen::NoChange);
        std::uniform_int_distribution<size_t> random_row(0, this->points.rows() - 1);
        std::vector<std::pair<size_t, size_t>> targets;
        targets.reserve(next - count);
        for (size_t entry = count; entry < next; ++entry) {
            const size_t rank = entry - count;
            const size_t row = rank < count && errors[entries[rank]] > 0 ? samples[entries[rank]]
                                                                         : random_row(utility::default_random());
            targets.emplace_back(row, entry);
        }
        copy_points_sorted(this->points, targets, centers);
        return centers;
    }
};

double error_slope(Probe first, Probe second) {
    return std::log(second.error / first.error) / std::log(static_cast<double>(second.count) / static_cast<double>(first.count));
}

std::vector<uint32_t> make_shuffle_order(size_t rows) {
    std::vector<uint32_t> order(rows);
    auto& rng = utility::default_random();
    // For large clouds (> 4 pages), shuffle at 65,536-row page granularity and within
    // each page so pack_cluster_points reads every ColdSH page sequentially once.
    if (rows > splat::Splat::PAGE_ROWS * 4) {
        const size_t full_pages = rows / splat::Splat::PAGE_ROWS;
        const size_t tail_rows = rows % splat::Splat::PAGE_ROWS;
        std::vector<size_t> page_order(full_pages);
        std::ranges::iota(page_order, 0uz);
        std::ranges::shuffle(page_order, rng);
        size_t dst = 0;
        for (size_t page : page_order) {
            const size_t page_start = page * splat::Splat::PAGE_ROWS;
            auto slice = std::span(order).subspan(dst, splat::Splat::PAGE_ROWS);
            std::ranges::iota(slice, static_cast<uint32_t>(page_start));
            std::ranges::shuffle(slice, rng);
            dst += splat::Splat::PAGE_ROWS;
        }
        if (tail_rows) {
            const size_t tail_start = full_pages * splat::Splat::PAGE_ROWS;
            auto slice = std::span(order).subspan(dst, tail_rows);
            std::ranges::iota(slice, static_cast<uint32_t>(tail_start));
            std::ranges::shuffle(slice, rng);
        }
        return order;
    }
    std::ranges::iota(order, 0u);
    std::ranges::shuffle(order, rng);
    return order;
}

Clustering search_palette(
    const splat::Splat& data, FeatureView points, size_t max_count, bool exact_allowed, double target
) {
    const size_t rows = points.rows();
    const auto workspace = EmeansWorkspace::for_device(points, max_count);
    auto scratch_reservation = storage::TieredCache::current()->budget().reserve_compute(
        static_cast<uint64_t>(rows) * (sizeof(float) + 2 * sizeof(uint32_t))
    );
    auto weights = sh_palette_weights(data);
    auto order = make_shuffle_order(rows);
    EmeansGpu session(points, weights, order, workspace);
    Trainer trainer { points, weights, order, session };
    auto align = [&](double count) {
        return static_cast<size_t>(std::clamp(
            std::ceil(count / static_cast<double>(PALETTE_ROW)) * static_cast<double>(PALETTE_ROW),
            static_cast<double>(PALETTE_ROW), static_cast<double>(max_count)
        ));
    };
    std::vector<double> center_errors;
    auto measure = [&](const Clustering& palette) {
        Probe probe {
            static_cast<size_t>(palette.centroids.rows()), color_error(points, palette, weights, center_errors)
        };
        utility::logger().info("SOG SH e-means entries=", probe.count, " colorError=", probe.error, " target=", target);
        return probe;
    };
    auto palette = trainer.train(trainer.seed(std::min(4096uz, max_count)), 3);
    auto best = measure(palette);
    if (best.error > target) {
        double slope = -0.15;
        while (best.error > target && best.count < max_count) {
            const double factor = slope < 0 && std::isfinite(slope) ? std::pow(target / best.error, 1 / slope) : 2;
            const size_t next = align(static_cast<double>(best.count) * std::clamp(factor, 1.1, 2.0));
            palette = trainer.train(trainer.grow(std::move(palette), next, center_errors), 2);
            const auto probe = measure(palette);
            slope = error_slope(best, probe);
            best = probe;
        }
        return best.error > target && exact_allowed ? point_palette(points) : std::move(palette);
    }
    Probe failing {}, previous {};
    for (size_t tried = 1; tried < 6 && best.count > PALETTE_ROW && best.error < target * 0.98; ++tried) {
        if (failing.count && static_cast<double>(best.count) <= 1.25 * static_cast<double>(failing.count)) {
            break;
        }
        const auto other = failing.count ? failing : previous;
        const double slope = other.count ? error_slope(best, other) : 0;
        const bool fitted = slope < 0 && std::isfinite(slope) && best.error > 0;
        const double ratio = fitted ? std::pow(target / best.error, 1 / slope) : 0;
        double next = static_cast<double>(best.count) / 4.0;
        if (failing.count) {
            const double guess = fitted
                                     ? static_cast<double>(best.count) * ratio
                                     : std::sqrt(static_cast<double>(best.count) * static_cast<double>(failing.count));
            next = std::min(static_cast<double>(best.count) / 1.05, std::max(static_cast<double>(failing.count) * 1.05, guess));
        } else if (fitted) {
            next = static_cast<double>(best.count) * std::clamp(std::pow(ratio, 0.7), 1 / 16.0, 1 / 1.2);
        }
        const size_t count = align(next);
        if (count >= best.count || count <= failing.count) {
            break;
        }
        auto candidate = trainer.train(trainer.seed(count), 3);
        const auto probe = measure(candidate);
        if (probe.error <= target) {
            previous = best;
            best = probe;
            palette = std::move(candidate);
        } else {
            failing = probe;
        }
    }
    return palette;
}

export Clustering cluster_sh_to_color_error(
    const splat::Splat& data, size_t limit, double target, uint32_t max_sh_degree = splat::MAX_SH_DEGREE
) {
    const FeatureView points(data, max_sh_degree);
    const size_t rows = points.rows();
    const bool exact_allowed = rows <= limit;
    const size_t max_count = exact_allowed && rows ? (rows - 1) / PALETTE_ROW * PALETTE_ROW : limit;
    if (!rows || max_count < PALETTE_ROW) {
        return point_palette(points);
    }
    try {
        return search_palette(data, points, max_count, exact_allowed, target);
    } catch (const gpu::AllocationFailure& error) {
        const size_t fixed = std::min({ std::bit_floor(rows), limit, 65536uz });
        utility::logger().info("SOG SH e-means workspace unavailable: ", error.what(), ", using ", fixed, " Lloyd entries");
        return k_means(points, fixed);
    }
}

} // namespace splat_transform::spatial
