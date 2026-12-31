export module splat_transform.spatial.core;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.splat;

namespace splat_transform::spatial {

// Borrow paged SH records without copying their coefficient storage.
// The feature permutation preserves the existing clustering arithmetic order.
export class FeatureView {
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

template<int R1, int C1, int R2, int C2>
Eigen::Matrix<float, R1 * R2, C1 * C2> kronecker_product(
    const Eigen::Matrix<float, R1, C1>& a, const Eigen::Matrix<float, R2, C2>& b
) {
    Eigen::Matrix<float, R1 * R2, C1 * C2> out;
    for (int j = 0; j < C1; ++j) {
        for (int i = 0; i < R1; ++i) {
            out.template block<R2, C2>(i * R2, j * C2) = a(i, j) * b;
        }
    }
    return out;
}

template<int32_t Size>
void rotate_band(float* base, const Eigen::Matrix<float, Size, Size>& rotation) {
    // Rows are coefficients, columns are RGB. Evaluate before overwriting input.
    Eigen::Map<Eigen::Matrix<float, Size, 3, Eigen::RowMajor>> coefficients(base);
    coefficients = (rotation * coefficients).eval();
}

// ShCoefficients rotation factors ported from the existing implementation.
// Original formulas: https://github.com/andrewwillmott/sh-lib
export class ShRotation {
public:
    explicit ShRotation(const Eigen::Matrix3f& rotation) {
        // First-order basis: (x, y, z) -> (y, -z, x).
        static const Eigen::Matrix3f basis { { 0, 1, 0 }, { 0, 0, -1 }, { 1, 0, 0 } };
        // Flatten tensor indices as a * dimension + b. These fixed maps retain
        // the signs, coefficient order and scalar polynomials of the original basis.
        static const Eigen::Matrix<float, 5, 9> projection2 = [] {
            const float h = std::sqrt(0.5f), q = std::sqrt(1.0f / 6);
            return Eigen::Matrix<float, 5, 9> {
                { 0, 0, h, 0, 0, 0, h, 0, 0 }, { 0, h, 0, h, 0, 0, 0, 0, 0 },
                { -q, 0, 0, 0, 2 * q, 0, 0, 0, -q }, { 0, 0, 0, 0, 0, h, 0, h, 0 },
                { -h, 0, 0, 0, 0, 0, 0, 0, h }
            };
        }();
        static const Eigen::Matrix<float, 9, 5> embedding2 = [] {
            const float h = std::sqrt(0.5f), q = std::sqrt(3.0f / 2);
            // Keep the original middle-column z^2 embedding; subtracting its
            // trace would only be equivalent for exactly orthogonal input matrices.
            return Eigen::Matrix<float, 9, 5> {
                { 0, 0, 0, 0, -h }, { 0, h, 0, 0, 0 }, { h, 0, 0, 0, 0 },
                { 0, h, 0, 0, 0 }, { 0, 0, q, 0, 0 }, { 0, 0, 0, h, 0 },
                { h, 0, 0, 0, 0 }, { 0, 0, 0, h, 0 }, { 0, 0, 0, 0, h }
            };
        }();
        static const Eigen::Matrix<float, 7, 15> projection3 = [] {
            Eigen::Matrix<float, 7, 15> result = Eigen::Matrix<float, 7, 15>::Zero();
            const float q = std::sqrt(1.0f / 6), a = std::sqrt(1.0f / 5), b = std::sqrt(1.0f / 60);
            const float c = std::sqrt(4.0f / 15), d = std::sqrt(1.0f / 10), e = std::sqrt(3.0f / 10);
            result(0, 4) = result(0, 10) = 0.5f;
            result(1, 3) = result(1, 5) = result(1, 11) = q;
            result(2, 2) = a;
            result(2, 4) = b;
            result(2, 6) = c;
            result(2, 10) = -b;
            result(3, 1) = result(3, 13) = -d;
            result(3, 7) = e;
            result(4, 0) = result(4, 14) = -b;
            result(4, 8) = c;
            result(4, 12) = a;
            result(5, 1) = -q;
            result(5, 9) = result(5, 13) = q;
            result(6, 0) = -0.5f;
            result(6, 14) = 0.5f;
            return result;
        }();
        static const Eigen::Matrix<float, 15, 7> embedding3 = [] {
            Eigen::Matrix<float, 15, 7> result = Eigen::Matrix<float, 15, 7>::Zero();
            result(0, 6) = -1;
            result(4, 0) = result(10, 0) = result(14, 6) = 1;
            result(5, 1) = result(9, 5) = std::sqrt(6.0f);
            result(6, 2) = result(8, 4) = std::sqrt(15.0f) / 2;
            result(7, 3) = std::sqrt(10.0f / 3);
            return result;
        }();
        this->sh1_.noalias() = basis * rotation * basis.transpose();
        this->sh2_.noalias() = projection2 * kronecker_product(this->sh1_, this->sh1_) * embedding2;
        this->sh3_.noalias() = projection3 * kronecker_product(this->sh1_, this->sh2_) * embedding3;
        // Orthonormal real Clebsch-Gordan projection from bands 1 x 3 onto band 4.
        // Rows are m=-4..4. Columns are (m1+1)*7 + (m3+3), in the same basis as sh1_ and sh3_.
        static const Eigen::Matrix<float, 9, 21> projection4 = [] {
            Eigen::Matrix<float, 9, 21> p = Eigen::Matrix<float, 9, 21>::Zero();
            const auto weight = [](float numerator) { return std::sqrt(numerator / 56.0f); };
            p(0, 6) = p(0, 14) = weight(28);
            p(1, 5) = p(1, 15) = weight(21);
            p(1, 7) = 0.5f;
            p(2, 4) = p(2, 16) = weight(15);
            p(2, 6) = weight(1);
            p(2, 8) = weight(24);
            p(2, 14) = -weight(1);
            p(3, 3) = weight(20);
            p(3, 5) = weight(3);
            p(3, 9) = weight(30);
            p(3, 15) = -weight(3);
            p(4, 2) = p(4, 18) = -weight(12);
            p(4, 10) = weight(32);
            p(5, 1) = p(5, 19) = -weight(3);
            p(5, 11) = weight(30);
            p(5, 17) = weight(20);
            p(6, 0) = p(6, 20) = -weight(1);
            p(6, 2) = -weight(15);
            p(6, 12) = weight(24);
            p(6, 18) = weight(15);
            p(7, 1) = -weight(21);
            p(7, 13) = 0.5f;
            p(7, 19) = weight(21);
            p(8, 0) = -weight(28);
            p(8, 20) = weight(28);
            return p;
        }();
        this->sh4_.noalias() = projection4 * kronecker_product(this->sh1_, this->sh3_) * projection4.transpose();
    }

    void apply_rest(std::span<float> sh_rest_row) const {
        const size_t count = sh_rest_row.size() / 3;
        if (count < 3) {
            return;
        }
        rotate_band<3>(sh_rest_row.data(), this->sh1_);
        if (count >= 8) {
            rotate_band<5>(sh_rest_row.data() + 3 * 3, this->sh2_);
        }
        if (count >= 15) {
            rotate_band<7>(sh_rest_row.data() + 8 * 3, this->sh3_);
        }
        if (count >= 24) {
            rotate_band<9>(sh_rest_row.data() + 15 * 3, this->sh4_);
        }
    }

    void apply(splat::ShCoefficients& sh) const {
        if (sh.size() <= 3) {
            return;
        }
        this->apply_rest(std::span<float>(sh.data() + 3, sh.size() - 3));
    }

    void apply(splat::Splat& cloud) const {
        if (cloud.empty() || cloud.sh_degree == 0) {
            return;
        }
        const uint64_t per_worker_bytes =
            static_cast<uint64_t>(splat::Splat::PAGE_ROWS) * cloud.sh_count() * sizeof(float);
        storage::parallel_pages(
            cloud.page_count(), per_worker_bytes,
            [&](size_t page) {
                auto chunk = cloud.pin_write_chunk(page, splat::ColSH, false, storage::PinHint::Streaming);
                for (size_t local = 0; local < chunk.count(); ++local) {
                    this->apply_rest(chunk.sh_row(local));
                }
            },
            cloud.table().cache()
        );
    }

private:
    Eigen::Matrix3f sh1_;
    Eigen::Matrix<float, 5, 5> sh2_;
    Eigen::Matrix<float, 7, 7> sh3_;
    Eigen::Matrix<float, 9, 9> sh4_;
};

export inline constexpr size_t MAX_CLUSTER_BATCH_ROWS = 262144;

export struct ClusterLimits {
    size_t storage_buffer_bytes;
    size_t workgroups;
    size_t memory_bytes;
};

export struct ClusterSchedule {
    size_t batch_rows;
    size_t cached_batches;
    size_t streaming_slots;
};

// Keep successful Lloyd batch recordings unless the measured throughput projects a long submission.
export constexpr size_t lloyd_submission_rows(
    size_t current, size_t sample_rows, double sample_seconds, size_t min_rows = 128
) {
    constexpr double SPLIT_SECONDS = 0.5;
    constexpr double TARGET_SECONDS = 0.25;
    if (!sample_rows || !(sample_seconds > 0) || sample_seconds * static_cast<double>(current) < SPLIT_SECONDS * static_cast<double>(sample_rows)) {
        return current;
    }
    const auto target = static_cast<size_t>(TARGET_SECONDS * static_cast<double>(sample_rows) / sample_seconds);
    const auto floor = std::max(128uz, min_rows / 128 * 128);
    return std::min(current, std::max(floor, target / 128 * 128));
}

export inline ClusterSchedule cluster_schedule(
    size_t rows, size_t centroids, size_t stride, ClusterLimits limits, size_t max_batch_rows = 0
) {
    if (!rows) {
        return { 0, 0, 0 };
    }
    const size_t fixed = centroids * (stride + 1) * sizeof(float);
    if (limits.memory_bytes <= fixed + 128 * (stride + 1) * sizeof(float)) {
        throw std::runtime_error("Insufficient GPU memory budget for clustering centroids and one batch");
    }
    size_t batch_rows = std::min(
        { limits.storage_buffer_bytes / (stride * sizeof(float)), limits.workgroups * 128, MAX_CLUSTER_BATCH_ROWS }
    );
    if (max_batch_rows) {
        batch_rows = std::min(batch_rows, max_batch_rows);
    }
    batch_rows = std::min(rows, std::max(128uz, batch_rows / 128 * 128));
    // Cache a single batch when it fits. Streaming needs up to two reusable slots.
    while (batch_rows > 128 &&
           fixed + batch_rows * (stride + 1) * sizeof(float) * (batch_rows < rows ? 2 : 1) > limits.memory_bytes) {
        batch_rows = std::max(128uz, batch_rows / 2 / 128 * 128);
    }
    const size_t batches = (rows + batch_rows - 1) / batch_rows;
    const size_t slot_bytes = batch_rows * (stride + 1) * sizeof(float);
    const size_t slots = std::max(1uz, (limits.memory_bytes - fixed) / slot_bytes);
    const size_t streams = slots < batches ? std::min(2uz, slots) : 0uz;
    return { batch_rows, streams ? slots - streams : batches, streams };
}

export struct Quantization {
    std::array<float, 256> centroids {};
    Eigen::Matrix<uint8_t, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor> labels;
};

export struct Clustering {
    Eigen::Matrix<float, Eigen::Dynamic, Eigen::Dynamic, Eigen::RowMajor> centroids;
    std::vector<uint32_t> labels;
};

export using Centers = decltype(Clustering::centroids);

std::mutex& large_quantize_mutex() noexcept {
    static std::mutex mutex;
    return mutex;
}

// Sorts `values` in-place and computes 256 1D centroids; returns {centroids, is_constant}.
std::pair<std::array<float, 256>, bool> compute_centroids_1d(std::vector<float>& values) {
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
    const size_t bins = std::min(1024uz, n);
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
        centers[i] = counts[i] > 0 ? static_cast<float>(sums[i] / static_cast<double>(counts[i]))
                                   : (static_cast<float>(i) + 0.5f) / static_cast<float>(bins);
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
    const size_t k = std::min(256uz, occupied);
    std::vector<float> previous(bins, 1e30f), current(bins, 1e30f);
    std::vector<std::vector<int32_t>> splits(k + 1, std::vector<int32_t>(bins, -1));
    for (size_t j = 0; j < bins; ++j) {
        previous[j] = cost(0, j);
    }
    for (size_t m = 2; m <= k; ++m) {
        std::ranges::fill(current, 1e30f);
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
        centroids[m - 1] = std::lerp(min, max, mean(static_cast<size_t>(s + 1), static_cast<size_t>(j)));
        j = s;
    }
    std::ranges::sort(std::span(centroids).first(k));
    std::ranges::fill(std::span(centroids).subspan(k), centroids[k - 1]);
    return { centroids, false };
}

std::array<float, 255> compute_boundaries_1d(const std::array<float, 256>& centroids) noexcept {
    std::array<float, 255> boundaries;
    for (size_t i = 0; i < boundaries.size(); ++i) {
        boundaries[i] = std::midpoint(centroids[i], centroids[i + 1]);
    }
    return boundaries;
}

Quantization quantize_small_values(std::span<const float> values, size_t rows, size_t columns) {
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

export template<typename Transform>
concept QuantizationTransform = std::invocable<Transform&, const float&> &&
                                std::convertible_to<std::invoke_result_t<Transform&, const float&>, float>;

export template<QuantizationTransform Transform = std::identity>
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
        large_lock = std::unique_lock<std::mutex>(large_quantize_mutex());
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
        return quantize_small_values(values, rows, columns);
    }

    // Large inputs: sort `values` in-place (no duplicate 3.6 GB copy), release `values` before
    // allocating `labels`, then stream AttributeView pages in parallel to assign labels.
    const auto [centroids, is_constant] = compute_centroids_1d(values);
    std::vector<float>().swap(values);
    values_reservation.release();

    auto labels_reservation = cache->budget().reserve_compute(total_values);
    result.centroids = centroids;
    result.labels.resize(static_cast<Eigen::Index>(rows), static_cast<Eigen::Index>(columns));
    if (is_constant) {
        result.labels.setZero();
        return result;
    }

    const auto boundaries = compute_boundaries_1d(centroids);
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
        constexpr uint64_t PER_WORKER_BYTES = static_cast<uint64_t>(CHUNK_ROWS) * 32;
        storage::parallel_pages(pages, PER_WORKER_BYTES, label_page, cache);
    } else {
        for (size_t page = 0; page < pages; ++page) {
            label_page(page);
        }
    }
    return result;
}

export template<QuantizationTransform Transform = std::identity>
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

} // namespace splat_transform::spatial
