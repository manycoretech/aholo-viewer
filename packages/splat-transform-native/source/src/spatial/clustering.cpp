#include <spatial/clustering.h>
#include <storage/tiered_cache.h>
#include <utility/radix_sort.h>
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <numeric>
#include <stdexcept>

namespace splat_transform::spatial {
std::mutex& detail::large_quantize_mutex() noexcept {
    static std::mutex mutex;
    return mutex;
}

std::pair<std::array<float, 256>, bool> detail::compute_centroids_1d(std::vector<float>& values) {
    std::array<float, 256> centroids {};
    const size_t n = values.size();
    if (!n) {
        return { centroids, true };
    }
    if (n > 1) {
        auto scratch_reservation =
            storage::TieredCache::current()->budget().reserve_compute(static_cast<uint64_t>(n) * sizeof(float));
        utility::radix_sort_inplace<32>(std::span<float>(values), utility::float_to_sortable_key);
    }
    const float min = values.front(), max = values.back(), range = max - min;
    if (range < 1e-20f) {
        centroids.fill(min);
        return { centroids, true };
    }
    if (!std::isfinite(range)) {
        throw std::runtime_error("Cannot quantize non-finite values");
    }
    const size_t bins = std::min<size_t>(1024, n);
    const float iqr = values[n * 3 / 4] - values[n / 4];
    const double beta = std::clamp(1.0 - static_cast<double>(iqr) / static_cast<double>(range), 0.5, 0.999);
    std::vector<size_t> counts(bins, 0);
    std::vector<double> sums(bins, 0.0);
    std::vector<float> centers(bins), weights(bins);
    for (size_t i = 0; i < n; ++i) {
        const double uniform = static_cast<double>(values[i] - min) / static_cast<double>(range);
        const double cdf = static_cast<double>(i) / static_cast<double>(n);
        const size_t bin = std::min(
            bins - 1,
            static_cast<size_t>(std::floor(static_cast<double>(bins) * (beta * cdf + (1.0 - beta) * uniform)))
        );
        ++counts[bin];
        sums[bin] += uniform;
    }
    size_t occupied = 0;
    std::vector<float> prefix(bins + 1, 0), prefix_x(bins + 1, 0), prefix_xx(bins + 1, 0);
    for (size_t i = 0; i < bins; ++i) {
        centers[i] = counts[i] > 0 ? static_cast<float>(sums[i] / static_cast<double>(counts[i])) : (i + 0.5f) / bins;
        weights[i] = std::sqrt(static_cast<float>(counts[i]));
        occupied += counts[i] > 0;
        prefix[i + 1] = prefix[i] + weights[i];
        prefix_x[i + 1] = prefix_x[i] + weights[i] * centers[i];
        prefix_xx[i + 1] = prefix_xx[i] + weights[i] * centers[i] * centers[i];
    }
    auto cost = [&](size_t a, size_t b) {
        const float w = prefix[b + 1] - prefix[a];
        const float x = prefix_x[b + 1] - prefix_x[a];
        return w <= 0 ? 0.0f : std::max(0.0f, prefix_xx[b + 1] - prefix_xx[a] - x * x / w);
    };
    auto mean = [&](size_t a, size_t b) {
        const float w = prefix[b + 1] - prefix[a];
        return w <= 0 ? std::midpoint(centers[a], centers[b])
                      : std::clamp((prefix_x[b + 1] - prefix_x[a]) / w, 0.0f, 1.0f);
    };
    const size_t k = std::min<size_t>(256, occupied);
    std::vector<float> previous(bins, 1e30f), current(bins, 1e30f);
    std::vector<std::vector<int32_t>> splits(k + 1, std::vector<int32_t>(bins, -1));
    for (size_t j = 0; j < bins; ++j) {
        previous[j] = cost(0, j);
    }
    for (size_t m = 2; m <= k; ++m) {
        std::fill(current.begin(), current.end(), 1e30f);
        for (size_t j = m - 1; j < bins; ++j) {
            float best = 1e30f;
            int32_t split = static_cast<int32_t>(m) - 2;
            for (size_t s = m - 2; s < j; ++s) {
                const float value = previous[s] + cost(s + 1, j);
                if (value < best) {
                    best = value;
                    split = static_cast<int32_t>(s);
                }
            }
            current[j] = best;
            splits[m][j] = split;
        }
        previous.swap(current);
    }
    int32_t j = static_cast<int32_t>(bins) - 1;
    for (size_t m = k; m > 0; --m) {
        const int32_t s = m > 1 ? splits[m][j] : -1;
        centroids[m - 1] = std::lerp(min, max, mean(s + 1, j));
        j = s;
    }
    std::ranges::sort(std::span(centroids).first(k));
    std::ranges::fill(std::span(centroids).subspan(k), centroids[k - 1]);
    return { centroids, false };
}
std::array<float, 255> detail::compute_boundaries_1d(const std::array<float, 256>& centroids) noexcept {
    std::array<float, 255> boundaries;
    for (size_t i = 0; i < boundaries.size(); ++i) {
        boundaries[i] = std::midpoint(centroids[i], centroids[i + 1]);
    }
    return boundaries;
}
Quantization detail::quantize_small_values(std::span<const float> values, size_t rows, size_t columns) {
    std::vector<float> sorted(values.begin(), values.end());
    const auto [centroids, is_constant] = compute_centroids_1d(sorted);
    Quantization result;
    result.centroids = centroids;
    result.labels.setZero(static_cast<Eigen::Index>(rows), static_cast<Eigen::Index>(columns));
    if (!is_constant) {
        const auto boundaries = compute_boundaries_1d(centroids);
        for (size_t i = 0; i < values.size(); ++i) {
            const auto bin = std::ranges::upper_bound(boundaries, values[i]);
            result.labels(static_cast<Eigen::Index>(i % rows), static_cast<Eigen::Index>(i / rows)) =
                static_cast<uint8_t>(bin - boundaries.begin());
        }
    }
    return result;
}
Clustering detail::point_palette(FeatureView points) {
    const size_t rows = points.rows();
    const size_t dims = points.dimensions();
    Clustering result { decltype(Clustering::centroids)(static_cast<Eigen::Index>(rows), static_cast<Eigen::Index>(dims)),
        std::vector<uint32_t>(rows) };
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
    std::iota(result.labels.begin(), result.labels.end(), 0);
    return result;
}
} // namespace splat_transform::spatial
