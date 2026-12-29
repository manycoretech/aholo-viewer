#pragma once
#include <spatial/features.h>
#include <splat/attribute_view.h>
#include <storage/tiered_cache.h>
#include <algorithm>
#include <array>
#include <concepts>
#include <cstdint>
#include <functional>
#include <mutex>
#include <numeric>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace splat_transform::spatial {
struct Quantization {
    std::array<float, 256> centroids {};
    Eigen::Matrix<uint8_t, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor> labels;
};
struct Clustering {
    Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor> centroids;
    std::vector<uint32_t> labels;
};
namespace detail {
Clustering point_palette(FeatureView points);
// Sorts `values` in-place and computes 256 1D centroids; returns {centroids, is_constant}.
std::pair<std::array<float, 256>, bool> compute_centroids_1d(std::vector<float>& values);
std::array<float, 255> compute_boundaries_1d(const std::array<float, 256>& centroids) noexcept;
Quantization quantize_small_values(std::span<const float> values, size_t rows, size_t columns);
std::mutex& large_quantize_mutex() noexcept;
} // namespace detail

template<typename Transform>
concept QuantizationTransform = std::invocable<Transform&, const float&> &&
                                std::convertible_to<std::invoke_result_t<Transform&, const float&>, float>;

template<QuantizationTransform Transform = std::identity>
Quantization quantize_1d(std::span<const splat::AttributeView> fields, Transform&& transform = {}) {
    const size_t rows = fields.empty() ? 0 : fields.front().size();
    const size_t columns = fields.size();
    const uint64_t total_values = static_cast<uint64_t>(rows) * columns;
    Quantization result;
    if (!total_values) {
        result.labels.setZero(static_cast<Eigen::Index>(rows), static_cast<Eigen::Index>(columns));
        return result;
    }

    constexpr uint64_t SINGLE_PASS_LIMIT = 65536;
    constexpr size_t CHUNK_ROWS = splat::Splat::PAGE_ROWS;
    auto cache = storage::TieredCache::current();
    const uint64_t values_bytes = total_values * sizeof(float);
    std::unique_lock<std::mutex> large_lock;
    if (!cache->budget().is_unlimited() && values_bytes > cache->budget().limit_bytes() / 8) {
        large_lock = std::unique_lock<std::mutex>(detail::large_quantize_mutex());
    }

    auto values_reservation = cache->budget().reserve_compute(values_bytes);
    std::vector<float> values;
    values.reserve(static_cast<size_t>(total_values));
    {
        std::vector<float> chunk(std::min(rows, CHUNK_ROWS));
        for (const auto& field : fields) {
            const size_t field_rows = field.size();
            for (size_t start = 0; start < field_rows; start += CHUNK_ROWS) {
                const size_t count = std::min(CHUNK_ROWS, field_rows - start);
                auto slice = std::span(chunk).first(count);
                field.copy_range(start, count, slice, storage::PinHint::Streaming);
                for (size_t i = 0; i < count; ++i) {
                    values.push_back(static_cast<float>(std::invoke(transform, slice[i])));
                }
            }
        }
    }

    if (total_values <= SINGLE_PASS_LIMIT) {
        return detail::quantize_small_values(values, rows, columns);
    }

    // Large inputs: sort `values` in-place (no duplicate 3.6 GB copy), release `values` before
    // allocating `labels`, then stream AttributeView pages in parallel to assign labels.
    const auto [centroids, is_constant] = detail::compute_centroids_1d(values);
    std::vector<float>().swap(values);
    values_reservation.release();

    auto labels_reservation = cache->budget().reserve_compute(total_values);
    result.centroids = centroids;
    result.labels.resize(static_cast<Eigen::Index>(rows), static_cast<Eigen::Index>(columns));
    if (is_constant) {
        result.labels.setZero();
        return result;
    }

    const auto boundaries = detail::compute_boundaries_1d(centroids);
    const size_t pages = (rows + CHUNK_ROWS - 1) / CHUNK_ROWS;
    auto label_page = [&](size_t page) {
        const size_t start = page * CHUNK_ROWS;
        const size_t count = std::min(CHUNK_ROWS, rows - start);
        std::vector<float> chunk(count);
        for (size_t col = 0; col < columns; ++col) {
            const size_t col_count = std::min(count, fields[col].size() - start);
            auto slice = std::span(chunk).first(col_count);
            fields[col].copy_range(start, col_count, slice, storage::PinHint::Streaming);
            for (size_t i = 0; i < col_count; ++i) {
                const float value = static_cast<float>(std::invoke(transform, slice[i]));
                const auto bin = std::ranges::upper_bound(boundaries, value);
                result.labels(static_cast<Eigen::Index>(start + i), static_cast<Eigen::Index>(col)) =
                    static_cast<uint8_t>(bin - boundaries.begin());
            }
        }
    };
    if constexpr (std::invocable<const std::remove_reference_t<Transform>&, const float&>) {
        constexpr uint64_t per_worker_bytes = static_cast<uint64_t>(CHUNK_ROWS) * 32;
        splat_transform::detail::parallel_pages(pages, per_worker_bytes, label_page, cache);
    } else {
        for (size_t page = 0; page < pages; ++page) {
            label_page(page);
        }
    }
    return result;
}

template<QuantizationTransform Transform = std::identity>
Quantization quantize_1d(
    const Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor>& fields, Transform&& transform = {}
) {
    std::vector<splat::AttributeView> attributes;
    attributes.reserve(static_cast<size_t>(fields.cols()));
    const std::span values(fields.data(), static_cast<size_t>(fields.size()));
    for (Eigen::Index c = 0; c < fields.cols(); ++c) {
        attributes.emplace_back(
            values.empty() ? values : values.subspan(static_cast<size_t>(c)), static_cast<size_t>(fields.cols())
        );
    }
    return quantize_1d(attributes, std::forward<Transform>(transform));
}

Clustering k_means(FeatureView points, size_t count, size_t iterations = 10);
std::vector<float> sh_palette_weights(const splat::Splat& data);
Clustering cluster_sh_to_color_error(
    const splat::Splat& data, size_t limit, double target, uint32_t max_sh_degree = splat::MAX_SH_DEGREE
);
} // namespace splat_transform::spatial
