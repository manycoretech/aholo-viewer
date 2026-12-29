#include <splat/splat.h>
#include <splat/attribute_view.h>
#include <utility/parallel.h>
#include <utility/radix_sort.h>
#include <utility/thread_pool.h>
#include <Eigen/Dense>
#include <storage/memory_budget.h>
#include <storage/tiered_cache.h>
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cmath>
#include <concepts>
#include <cstdint>
#include <limits>
#include <memory>
#include <numeric>
#include <stdexcept>
#include <utility>
#include <vector>

namespace splat_transform::splat {
namespace {
storage::TableSchema make_splat_schema(uint32_t sh_degree) {
    if (sh_degree > MAX_SH_DEGREE) {
        throw std::runtime_error("Unsupported SH degree");
    }
    storage::TableSchema schema;
    schema.preferred_page_rows = static_cast<uint32_t>(Splat::PAGE_ROWS);
    schema.fields.reserve(sh_degree > 0 ? 15 : 14);

    // Partition 0: Hot spatial & opacity (16 B/row)
    for (const char* name : { "x", "y", "z", "alpha" }) {
        schema.fields.push_back(
            storage::FieldDesc {
                .name = name,
                .type = storage::ElementType::Float32,
                .arity = 1,
                .tier = storage::ResidencyTier::Hot,
                .pattern = storage::AccessPattern::ColumnarSoA,
                .partition_group = 0 }
        );
    }

    // Partition 1: Warm shape (28 B/row; quat_w defaults to 1.0f for identity quaternion)
    for (const char* name : { "scale_x", "scale_y", "scale_z", "quat_x", "quat_y", "quat_z" }) {
        schema.fields.push_back(
            storage::FieldDesc {
                .name = name,
                .type = storage::ElementType::Float32,
                .arity = 1,
                .tier = storage::ResidencyTier::Warm,
                .pattern = storage::AccessPattern::ColumnarSoA,
                .partition_group = 1 }
        );
    }
    {
        storage::FieldDesc quat_w {
            .name = "quat_w",
            .type = storage::ElementType::Float32,
            .arity = 1,
            .tier = storage::ResidencyTier::Warm,
            .pattern = storage::AccessPattern::ColumnarSoA,
            .partition_group = 1
        };
        quat_w.with_default<float>(1.0f);
        schema.fields.push_back(std::move(quat_w));
    }

    // Partition 2: Warm base DC color (12 B/row)
    for (const char* name : { "red", "green", "blue" }) {
        schema.fields.push_back(
            storage::FieldDesc {
                .name = name,
                .type = storage::ElementType::Float32,
                .arity = 1,
                .tier = storage::ResidencyTier::Warm,
                .pattern = storage::AccessPattern::ColumnarSoA,
                .partition_group = 2 }
        );
    }

    // Partition 3: Cold higher-order SH (only when sh_degree > 0)
    if (sh_degree > 0) {
        schema.fields.push_back(
            storage::FieldDesc {
                .name = "sh_rest",
                .type = storage::ElementType::Float32,
                .arity = static_cast<uint32_t>(SH_COUNTS[sh_degree]),
                .tier = storage::ResidencyTier::Cold,
                .pattern = storage::AccessPattern::RowMajorTuple,
                .partition_group = 3 }
        );
    }

    return schema;
}

bool schema_matches(const storage::TieredTable& table, uint32_t sh_degree) noexcept {
    const size_t expected_partitions = sh_degree > 0 ? 4 : 3;
    if (table.partition_count() != expected_partitions) {
        return false;
    }
    if (sh_degree > 0) {
        const auto& partitions = table.layout().partitions;
        if (partitions.size() < 4 || partitions[3].fields.empty()) {
            return false;
        }
        return partitions[3].fields[0].arity == SH_COUNTS[sh_degree];
    }
    return true;
}

uint32_t attribute_column_mask(size_t attr) noexcept {
    if (attr < ScaleX || attr == Alpha) {
        return ColHot;
    }
    if (attr < Red) {
        return ColShape;
    }
    if (attr < Alpha) {
        return ColColor;
    }
    return ColSH;
}

template<typename Chunk>
    requires std::same_as<std::remove_const_t<Chunk>, SplatChunkReadView> ||
             std::same_as<std::remove_const_t<Chunk>, SplatChunkWriteView>
auto scalar_column(Chunk& chunk, size_t attr) noexcept {
    using Elem = std::conditional_t<std::is_const_v<Chunk>, const float, float>;
    switch (attr) {
    case X:
        return chunk.x();
    case Y:
        return chunk.y();
    case Z:
        return chunk.z();
    case ScaleX:
        return chunk.scale_x();
    case ScaleY:
        return chunk.scale_y();
    case ScaleZ:
        return chunk.scale_z();
    case QuatX:
        return chunk.quat_x();
    case QuatY:
        return chunk.quat_y();
    case QuatZ:
        return chunk.quat_z();
    case QuatW:
        return chunk.quat_w();
    case Red:
        return chunk.red();
    case Green:
        return chunk.green();
    case Blue:
        return chunk.blue();
    case Alpha:
        return chunk.alpha();
    default:
        return std::span<Elem> {};
    }
}

struct SelectionProfile {
    bool is_identity = true;
    bool non_decreasing = true;
    bool strictly_increasing = true;
};

SelectionProfile classify_selection_indices(std::span<const uint32_t> indices, size_t src_size) {
    SelectionProfile profile;
    profile.is_identity = (indices.size() == src_size);
    for (size_t i = 0; i < indices.size(); ++i) {
        const uint32_t idx = indices[i];
        if (idx >= src_size) {
            throw std::out_of_range("Splat selection index out of range");
        }
        if (idx != i) {
            profile.is_identity = false;
        }
        if (i > 0) {
            if (idx <= indices[i - 1]) {
                profile.strictly_increasing = false;
            }
            if (idx < indices[i - 1]) {
                profile.non_decreasing = false;
            }
        }
    }
    return profile;
}

class HotPointCursor {
public:
    explicit HotPointCursor(const Splat& data, storage::PinHint hint = storage::PinHint::Normal) noexcept
        : data_(data), hint_(hint) {}

    Eigen::Vector3f at(uint32_t index) {
        const size_t page = static_cast<size_t>(index) >> Splat::PAGE_SHIFT;
        const size_t local = static_cast<size_t>(index) & Splat::PAGE_MASK;
        if (page != this->cached_page_) {
            this->chunk_ = this->data_.pin_read_chunk(page, ColHot, this->hint_);
            this->cached_page_ = page;
            this->xs_ = this->chunk_.x();
            this->ys_ = this->chunk_.y();
            this->zs_ = this->chunk_.z();
        }
        return { this->xs_[local], this->ys_[local], this->zs_[local] };
    }

private:
    const Splat& data_;
    storage::PinHint hint_;
    size_t cached_page_ = SIZE_MAX;
    SplatChunkReadView chunk_;
    std::span<const float> xs_;
    std::span<const float> ys_;
    std::span<const float> zs_;
};

void copy_partition_row(
    const storage::PartitionPlan& plan,
    const storage::PartitionReadLease& src,
    size_t src_local,
    storage::PartitionWriteLease& dst,
    size_t dst_local
) noexcept {
    if (plan.layout == storage::AccessPattern::ColumnarSoA) {
        const size_t field_count = plan.fields.size();
        for (size_t f = 0; f < field_count; ++f) {
            dst.column<float>(f)[dst_local] = src.column<float>(f)[src_local];
        }
    } else {
        const size_t stride = plan.row_stride_bytes / sizeof(float);
        const auto src_tuples = src.tuples<float>();
        auto dst_tuples = dst.tuples<float>();
        std::copy_n(src_tuples.data() + src_local * stride, stride, dst_tuples.data() + dst_local * stride);
    }
}

void copy_partition_row_in_page(
    const storage::PartitionPlan& plan,
    storage::PartitionWriteLease& lease,
    size_t src_local,
    size_t dst_local
) noexcept {
    if (plan.layout == storage::AccessPattern::ColumnarSoA) {
        const size_t field_count = plan.fields.size();
        for (size_t f = 0; f < field_count; ++f) {
            auto col = lease.column<float>(f);
            col[dst_local] = col[src_local];
        }
    } else {
        const size_t stride = plan.row_stride_bytes / sizeof(float);
        auto tuples = lease.tuples<float>();
        std::copy_n(tuples.data() + src_local * stride, stride, tuples.data() + dst_local * stride);
    }
}

Splat select_out_of_core(
    const Splat& src,
    Splat* mutable_src,
    std::span<const uint32_t> indices,
    bool non_decreasing
) {
    Splat output(indices.size(), src.sh_degree, src.table().cache());
    const size_t src_pages = src.page_count();
    const size_t dst_pages = output.page_count();
    const size_t part_count = src.table().partition_count();
    const auto cache = src.table().cache() ? src.table().cache() : storage::TieredCache::current();

    // Process partitions in reverse order (ColSH -> ColColor -> ColShape -> ColHot):
    // 1. On rvalue select, heavy source partitions (ColdSH = 76% of data) are dropped immediately.
    // 2. ColHot finishes last so it stays warm in L1 for subsequent spatial operations.
    for (size_t part = part_count; part-- > 0;) {
        const auto& plan = src.table().layout().partitions[part];

        if (src_pages == 1) {
            auto src_lease = src.table().pin_read_partition(part, 0, storage::PinHint::Streaming);
            for (size_t dst_page = 0; dst_page < dst_pages; ++dst_page) {
                const size_t dst_start = dst_page * Splat::PAGE_ROWS;
                const size_t dst_rows = output.page_row_count(dst_page);
                auto dst_lease = output.table().pin_write_partition(
                    part, dst_page, true, storage::PinHint::Streaming
                );
                if (plan.layout == storage::AccessPattern::ColumnarSoA) {
                    const size_t field_count = plan.fields.size();
                    for (size_t f = 0; f < field_count; ++f) {
                        const float* src_col = src_lease.column<float>(f).data();
                        float* dst_col = dst_lease.column<float>(f).data();
                        for (size_t i = 0; i < dst_rows; ++i) {
                            dst_col[i] = src_col[indices[dst_start + i]];
                        }
                    }
                } else {
                    const size_t stride = plan.row_stride_bytes / sizeof(float);
                    const float* src_ptr = src_lease.tuples<float>().data();
                    float* dst_ptr = dst_lease.tuples<float>().data();
                    for (size_t i = 0; i < dst_rows; ++i) {
                        std::copy_n(
                            src_ptr + static_cast<size_t>(indices[dst_start + i]) * stride,
                            stride,
                            dst_ptr + i * stride
                        );
                    }
                }
            }
        } else if (non_decreasing) {
            size_t cached_src_page = SIZE_MAX;
            storage::PartitionReadLease src_lease;
            for (size_t dst_page = 0; dst_page < dst_pages; ++dst_page) {
                const size_t dst_start = dst_page * Splat::PAGE_ROWS;
                const size_t dst_rows = output.page_row_count(dst_page);
                auto dst_lease = output.table().pin_write_partition(
                    part, dst_page, true, storage::PinHint::Streaming
                );
                for (size_t i = 0; i < dst_rows; ++i) {
                    const size_t src_row = indices[dst_start + i];
                    const size_t src_page = src_row >> Splat::PAGE_SHIFT;
                    const size_t src_local = src_row & Splat::PAGE_MASK;
                    if (src_page != cached_src_page) {
                        src_lease.reset();
                        src_lease = src.table().pin_read_partition(part, src_page, storage::PinHint::Streaming);
                        cached_src_page = src_page;
                    }
                    copy_partition_row(plan, src_lease, src_local, dst_lease, i);
                }
            }
        } else {
            // Non-monotonic multi-page permutation (e.g., Morton order):
            // Window destination pages so pinned destination pages + concurrent source-page
            // workers fit cleanly inside L1 budget without evicting dirty destination pages
            // mid-window. Within each window, bucket rows by `src_page` (O(window_rows) counting
            // sort) so each source page is pinned and read at most once per window in parallel.
            const uint64_t page_bytes = static_cast<uint64_t>(std::max<size_t>(1, plan.page_byte_size));
            const uint64_t bytes_per_win_page =
                page_bytes + static_cast<uint64_t>(Splat::PAGE_ROWS) * sizeof(uint32_t);
            const bool is_unlimited = !cache || cache->budget().is_unlimited();
            const uint64_t limit = is_unlimited ? 0 : cache->budget().limit_bytes();
            const uint64_t reserved = is_unlimited ? 0 : cache->budget().reserved_bytes();
            const uint64_t available = (!is_unlimited && limit > reserved) ? (limit - reserved) : 0;
            const size_t dst_window_pages =
                is_unlimited ? dst_pages
                             : std::clamp<size_t>(
                                   static_cast<size_t>(
                                       ((available / 5) * 3) / std::max<uint64_t>(bytes_per_win_page, 1)
                                   ),
                                   size_t { 1 },
                                   dst_pages
                               );

            std::vector<size_t> counts(src_pages + 1, 0);
            std::vector<size_t> offsets(src_pages + 1, 0);
            std::vector<size_t> cursors(src_pages + 1, 0);
            std::vector<uint32_t> bucket_dst_rows;

            auto& pool = utility::threading::default_pool();
            const size_t max_pool_workers = std::min(src_pages, pool.thread_count());

            for (size_t dst_p_begin = 0; dst_p_begin < dst_pages; dst_p_begin += dst_window_pages) {
                const size_t dst_p_end = std::min(dst_pages, dst_p_begin + dst_window_pages);
                const size_t win_pages = dst_p_end - dst_p_begin;
                const size_t row_begin = dst_p_begin * Splat::PAGE_ROWS;
                const size_t row_end = std::min(indices.size(), dst_p_end * Splat::PAGE_ROWS);
                const size_t window_rows = row_end - row_begin;

                storage::ScopedReservation bucket_res;
                const uint64_t scratch_bytes = static_cast<uint64_t>(window_rows) * sizeof(uint32_t);
                if (cache && scratch_bytes >= (uint64_t { 1 } << 20)) {
                    bucket_res = cache->budget().reserve_compute(scratch_bytes);
                }

                std::fill(counts.begin(), counts.end(), size_t { 0 });
                for (size_t dst_row = row_begin; dst_row < row_end; ++dst_row) {
                    ++counts[static_cast<size_t>(indices[dst_row]) >> Splat::PAGE_SHIFT];
                }
                size_t running = 0;
                for (size_t sp = 0; sp < src_pages; ++sp) {
                    offsets[sp] = running;
                    running += counts[sp];
                }
                offsets[src_pages] = running;

                bucket_dst_rows.resize(window_rows);
                std::copy(offsets.begin(), offsets.end(), cursors.begin());
                for (size_t dst_row = row_begin; dst_row < row_end; ++dst_row) {
                    const size_t sp = static_cast<size_t>(indices[dst_row]) >> Splat::PAGE_SHIFT;
                    bucket_dst_rows[cursors[sp]++] = static_cast<uint32_t>(dst_row);
                }

                // Keep every destination page in this window pinned for the entire scatter pass
                // so active dirty destination pages can never be evicted & re-faulted mid-window.
                std::vector<storage::PartitionWriteLease> dst_leases;
                dst_leases.reserve(win_pages);
                for (size_t dp = dst_p_begin; dp < dst_p_end; ++dp) {
                    dst_leases.push_back(
                        output.table().pin_write_partition(part, dp, true, storage::PinHint::Streaming)
                    );
                }

                // Bound concurrent source-page workers by remaining memory budget after pinned
                // destination pages + bucket scratch so L1 stays strictly inside memoryLimit.
                size_t workers = 1;
                if (max_pool_workers > 1) {
                    if (is_unlimited) {
                        workers = max_pool_workers;
                    } else {
                        const uint64_t win_pinned_bytes = static_cast<uint64_t>(win_pages) * page_bytes;
                        const uint64_t cur_reserved = cache->budget().reserved_bytes();
                        const uint64_t budget_left =
                            limit > (cur_reserved + win_pinned_bytes) ? (limit - cur_reserved - win_pinned_bytes) : 0;
                        const uint64_t by_window_headroom = budget_left / std::max<uint64_t>(page_bytes * 2, 1);
                        const uint64_t by_recommended = cache->budget().recommended_concurrency(
                            page_bytes, static_cast<uint32_t>(max_pool_workers)
                        );
                        workers = static_cast<size_t>(std::clamp<uint64_t>(
                            std::min(by_window_headroom, by_recommended),
                            uint64_t { 1 },
                            static_cast<uint64_t>(max_pool_workers)
                        ));
                    }
                }

                const size_t stride = plan.row_stride_bytes / sizeof(float);
                const size_t field_count = plan.fields.size();
                auto scatter_src_page = [&](size_t sp) {
                    const size_t b_begin = offsets[sp];
                    const size_t b_end = offsets[sp + 1];
                    if (b_begin == b_end) {
                        return;
                    }
                    auto src_lease = src.table().pin_read_partition(part, sp, storage::PinHint::Streaming);
                    for (size_t k = b_begin; k < b_end;) {
                        const size_t dst_page = static_cast<size_t>(bucket_dst_rows[k]) >> Splat::PAGE_SHIFT;
                        auto& dst_lease = dst_leases[dst_page - dst_p_begin];
                        size_t k_end = k + 1;
                        while (k_end < b_end &&
                               (static_cast<size_t>(bucket_dst_rows[k_end]) >> Splat::PAGE_SHIFT) == dst_page) {
                            ++k_end;
                        }
                        if (plan.layout == storage::AccessPattern::ColumnarSoA) {
                            for (size_t f = 0; f < field_count; ++f) {
                                const float* src_col = src_lease.column<float>(f).data();
                                float* dst_col = dst_lease.column<float>(f).data();
                                for (size_t j = k; j < k_end; ++j) {
                                    const size_t dst_row = bucket_dst_rows[j];
                                    const size_t src_local = static_cast<size_t>(indices[dst_row]) & Splat::PAGE_MASK;
                                    dst_col[dst_row & Splat::PAGE_MASK] = src_col[src_local];
                                }
                            }
                        } else {
                            const float* src_ptr = src_lease.tuples<float>().data();
                            float* dst_ptr = dst_lease.tuples<float>().data();
                            for (size_t j = k; j < k_end; ++j) {
                                const size_t dst_row = bucket_dst_rows[j];
                                const size_t src_local = static_cast<size_t>(indices[dst_row]) & Splat::PAGE_MASK;
                                std::copy_n(
                                    src_ptr + src_local * stride,
                                    stride,
                                    dst_ptr + (dst_row & Splat::PAGE_MASK) * stride
                                );
                            }
                        }
                        k = k_end;
                    }
                };

                utility::threading::parallel_chunks(
                    src_pages,
                    1,
                    [&](size_t begin, size_t end) {
                        for (size_t sp = begin; sp < end; ++sp) {
                            scatter_src_page(sp);
                        }
                    },
                    workers
                );
            }
        }

        if (mutable_src != nullptr) {
            if (part > 0) {
                mutable_src->table().drop_tail_partitions(part);
            } else {
                mutable_src->clear();
            }
        }
    }

    return output;
}

uint32_t interleave(uint32_t x) noexcept {
    x &= 0x3ffu;
    x = (x ^ (x << 16)) & 0xff0000ffu;
    x = (x ^ (x << 8)) & 0x0300f00fu;
    x = (x ^ (x << 4)) & 0x030c30c3u;
    return (x ^ (x << 2)) & 0x09249249u;
}

uint32_t encode_morton(
    float x, float y, float z, const Eigen::Vector3f& min, const Eigen::Vector3f& scale
) noexcept {
    const auto quantize = [](float v, float lo, float s) noexcept -> uint32_t {
        const float scaled = (v - lo) * s;
        if (!std::isfinite(scaled)) {
            return 0u;
        }
        return static_cast<uint32_t>(std::clamp(scaled, 0.0f, 1023.0f));
    };
    return interleave(quantize(x, min[0], scale[0])) |
           (interleave(quantize(y, min[1], scale[1])) << 1) |
           (interleave(quantize(z, min[2], scale[2])) << 2);
}

struct MortonEntry {
    uint32_t code;
    uint32_t idx;
};
} // namespace

ShCoefficients::ShCoefficients() noexcept = default;

ShCoefficients::ShCoefficients(size_t size) : size_(size) {
    if (size > 3) {
        this->storage_.emplace<Heap>(std::make_unique<float[]>(size));
    }
}

ShCoefficients::ShCoefficients(const ShCoefficients& other) : ShCoefficients(other.size_) {
    std::copy_n(other.data(), this->size_, this->data());
}

ShCoefficients::ShCoefficients(ShCoefficients&& other) noexcept
    : size_(std::exchange(other.size_, 0)), storage_(std::move(other.storage_)) {
    other.storage_.emplace<Inline>();
}

ShCoefficients& ShCoefficients::operator=(const ShCoefficients& other) {
    if (this != &other) {
        ShCoefficients copy(other);
        this->swap(copy);
    }
    return *this;
}

ShCoefficients& ShCoefficients::operator=(ShCoefficients&& other) noexcept {
    if (this != &other) {
        this->size_ = std::exchange(other.size_, 0);
        this->storage_ = std::move(other.storage_);
        other.storage_.emplace<Inline>();
    }
    return *this;
}

void ShCoefficients::swap(ShCoefficients& other) noexcept {
    std::swap(this->size_, other.size_);
    this->storage_.swap(other.storage_);
}

void ShCoefficients::resize(size_t size) {
    if (size == this->size_) {
        return;
    }
    ShCoefficients replacement(size);
    std::copy_n(this->data(), std::min(this->size_, size), replacement.data());
    this->swap(replacement);
}

ShCoefficients::~ShCoefficients() noexcept = default;

Gaussian::Gaussian(uint32_t sh_degree) {
    if (sh_degree > MAX_SH_DEGREE) {
        throw std::runtime_error("Unsupported SH degree");
    }
    this->sh = ShCoefficients(3 + SH_COUNTS[sh_degree]);
}

Eigen::AlignedBox3f Gaussian::bounding_box(float k) const {
    return Gaussian::bounding_box(this->mean, this->scale, this->rotation, k);
}

Eigen::Matrix3f Gaussian::covariance() const {
    return Gaussian::covariance(this->scale, this->rotation);
}

void Gaussian::set_covariance(const Eigen::Matrix3f& covariance) {
    auto matrix = covariance;
    Eigen::SelfAdjointEigenSolver<Eigen::Matrix3f> eigen_solver(matrix);
    auto eigen_values = eigen_solver.eigenvalues();
    auto eigen_vectors = eigen_solver.eigenvectors();

    if (eigen_values.hasNaN()) {
        throw std::runtime_error("Found Nans in covariance decomposing!");
    }

    for (int iter = 0;
        iter < 16 && (eigen_values[0] == 0.0f || eigen_values[1] == 0.0f || eigen_values[2] == 0.0f);
        ++iter) {
        matrix(0, 0) += std::max(std::abs(matrix(0, 0)) * 0.0001f, std::numeric_limits<float>::epsilon());
        matrix(1, 1) += std::max(std::abs(matrix(1, 1)) * 0.0001f, std::numeric_limits<float>::epsilon());
        matrix(2, 2) += std::max(std::abs(matrix(2, 2)) * 0.0001f, std::numeric_limits<float>::epsilon());

        Eigen::SelfAdjointEigenSolver<Eigen::Matrix3f> eigen_solver2(matrix);
        eigen_values = eigen_solver2.eigenvalues();
        eigen_vectors = eigen_solver2.eigenvectors();
    }
    if (eigen_values.hasNaN()) {
        throw std::runtime_error("Found Nans in covariance decomposing!");
    }

    auto v1 = eigen_vectors.col(0);
    auto v2 = eigen_vectors.col(1);
    auto v3 = eigen_vectors.col(2);

    auto orientation = v1.cross(v2);

    if (orientation.dot(v3) < 0) {
        eigen_vectors.col(2) *= -1;
    }

    float a = std::sqrt(std::abs(eigen_values.x()));
    float b = std::sqrt(std::abs(eigen_values.y()));
    float c = std::sqrt(std::abs(eigen_values.z()));

    this->scale = { a, b, c };
    this->rotation = Eigen::Quaternionf(eigen_vectors);
    this->rotation.normalize();
}

float Gaussian::area() const {
    return Gaussian::area(this->scale);
}

bool Gaussian::validate(float opacity_prune) const {
    return this->scale.allFinite() && this->scale.cwiseGreater(0.0f).all() && std::isfinite(this->opacity) &&
           this->opacity >= opacity_prune;
}

SplatChunkReadView::SplatChunkReadView(
    size_t start_row,
    size_t count,
    uint32_t sh_degree,
    storage::PartitionReadLease hot,
    storage::PartitionReadLease shape,
    storage::PartitionReadLease color,
    storage::PartitionReadLease sh
) noexcept
    : start_row_(start_row),
      count_(count),
      sh_degree_(sh_degree),
      hot_(std::move(hot)),
      shape_(std::move(shape)),
      color_(std::move(color)),
      sh_(std::move(sh)) {}

float SplatChunkReadView::attribute(size_t local_index, size_t attr) const noexcept {
    if (attr < ShOffset) {
        const auto col = scalar_column(*this, attr);
        if (!col.empty()) {
            return col[local_index];
        }
        return attr == QuatW ? 1.0f : 0.0f;
    }
    const size_t sh_index = attr - ShOffset;
    if (this->sh_ && sh_index < this->sh_count()) {
        return this->sh_row(local_index)[sh_index];
    }
    return 0.0f;
}

Gaussian SplatChunkReadView::get(size_t local_index) const {
    Gaussian point(this->sh_degree_);
    if (this->hot_) {
        point.mean = Eigen::Vector3f(this->x()[local_index], this->y()[local_index], this->z()[local_index]);
        point.opacity = this->alpha()[local_index];
    }
    if (this->shape_) {
        point.scale =
            Eigen::Vector3f(this->scale_x()[local_index], this->scale_y()[local_index], this->scale_z()[local_index]);
        point.rotation.coeffs() = Eigen::Vector4f(
            this->quat_x()[local_index], this->quat_y()[local_index], this->quat_z()[local_index],
            this->quat_w()[local_index]
        );
    }
    if (this->color_) {
        point.sh[0] = this->red()[local_index];
        point.sh[1] = this->green()[local_index];
        point.sh[2] = this->blue()[local_index];
    }
    if (this->sh_ && this->sh_count() > 0) {
        const auto row = this->sh_row(local_index);
        std::copy_n(row.data(), row.size(), point.sh.data() + 3);
    }
    return point;
}

SplatChunkWriteView::SplatChunkWriteView(
    size_t start_row,
    size_t count,
    uint32_t sh_degree,
    storage::PartitionWriteLease hot,
    storage::PartitionWriteLease shape,
    storage::PartitionWriteLease color,
    storage::PartitionWriteLease sh
) noexcept
    : start_row_(start_row),
      count_(count),
      sh_degree_(sh_degree),
      hot_(std::move(hot)),
      shape_(std::move(shape)),
      color_(std::move(color)),
      sh_(std::move(sh)) {}

void SplatChunkWriteView::set_attribute(size_t local_index, size_t attr, float value) noexcept {
    if (attr < ShOffset) {
        const auto col = scalar_column(*this, attr);
        if (!col.empty()) {
            col[local_index] = value;
        }
        return;
    }
    const size_t sh_index = attr - ShOffset;
    if (this->sh_ && sh_index < this->sh_count()) {
        this->sh_row(local_index)[sh_index] = value;
    }
}

void SplatChunkWriteView::set(size_t local_index, const Gaussian& point) noexcept {
    if (this->hot_) {
        this->x()[local_index] = point.mean.x();
        this->y()[local_index] = point.mean.y();
        this->z()[local_index] = point.mean.z();
        this->alpha()[local_index] = point.opacity;
    }
    if (this->shape_) {
        this->scale_x()[local_index] = point.scale.x();
        this->scale_y()[local_index] = point.scale.y();
        this->scale_z()[local_index] = point.scale.z();
        const auto coeffs = point.rotation.coeffs();
        this->quat_x()[local_index] = coeffs[0];
        this->quat_y()[local_index] = coeffs[1];
        this->quat_z()[local_index] = coeffs[2];
        this->quat_w()[local_index] = coeffs[3];
    }
    if (this->color_) {
        this->red()[local_index] = point.sh.size() > 0 ? point.sh[0] : 0.0f;
        this->green()[local_index] = point.sh.size() > 1 ? point.sh[1] : 0.0f;
        this->blue()[local_index] = point.sh.size() > 2 ? point.sh[2] : 0.0f;
    }
    if (this->sh_ && this->sh_count() > 0) {
        auto row = this->sh_row(local_index);
        const size_t available = point.sh.size() > 3 ? std::min(row.size(), point.sh.size() - 3) : size_t { 0 };
        if (available > 0) {
            std::copy_n(point.sh.data() + 3, available, row.data());
        }
        if (available < row.size()) {
            std::fill_n(row.data() + available, row.size() - available, 0.0f);
        }
    }
}

Splat::Splat() = default;

Splat::Splat(size_t count, uint32_t degree, std::shared_ptr<storage::TieredCache> cache) : sh_degree(degree) {
    if (degree > MAX_SH_DEGREE || count > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("Unsupported splat size or SH degree");
    }
    this->table_ = storage::TieredTable(make_splat_schema(degree), count, std::move(cache));
}

void Splat::resize(size_t count) {
    if (this->sh_degree > MAX_SH_DEGREE || count > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("Unsupported splat size or SH degree");
    }
    if (!schema_matches(this->table_, this->sh_degree)) {
        if (this->table_.empty()) {
            this->table_ = storage::TieredTable(make_splat_schema(this->sh_degree), count, this->table_.cache());
            return;
        }
        this->resize(count, this->sh_degree);
        return;
    }
    this->table_.resize(count);
}

void Splat::resize(size_t count, uint32_t new_sh_degree) {
    if (new_sh_degree > MAX_SH_DEGREE || count > std::numeric_limits<uint32_t>::max()) {
        throw std::runtime_error("Unsupported splat size or SH degree");
    }
    if (this->table_.empty() || count == 0) {
        this->sh_degree = new_sh_degree;
        this->table_ = storage::TieredTable(make_splat_schema(new_sh_degree), count, this->table_.cache());
        if (count == 0) {
            this->block_offsets.clear();
            this->block_counts.clear();
            this->bounding_box = Eigen::AlignedBox3f();
        }
        return;
    }
    if (schema_matches(this->table_, new_sh_degree)) {
        this->sh_degree = new_sh_degree;
        this->resize(count);
        return;
    }
    const size_t old_count = this->size();
    if (count < old_count) {
        this->table_.resize(count);
    }
    if (new_sh_degree == 0) {
        this->table_.drop_tail_partitions(3);
        this->sh_degree = 0;
        if (count > old_count) {
            this->resize(count);
        }
        return;
    }

    const size_t common_rows = std::min(old_count, count);
    storage::TieredTable next(make_splat_schema(new_sh_degree), count, this->table_.cache());
    const size_t common_pages = (common_rows + PAGE_ROWS - 1) / PAGE_ROWS;

    // Share full pages (and trailing partial page if count == old_count) of Partitions 0..2 with zero copy.
    for (size_t part = 0; part < 3; ++part) {
        const auto& plan = next.layout().partitions[part];
        for (size_t page = 0; page < common_pages; ++page) {
            const size_t valid_rows = std::min(PAGE_ROWS, common_rows - page * PAGE_ROWS);
            if (valid_rows == PAGE_ROWS || count == common_rows) {
                next.set_shared_page_block(part, page, this->table_.share_page_block(part, page));
            } else {
                auto src_lease = this->table_.pin_read_partition(part, page, storage::PinHint::Streaming);
                auto dst_lease = next.pin_write_partition(part, page, false, storage::PinHint::Streaming);
                for (size_t f = 0; f < plan.fields.size(); ++f) {
                    std::copy_n(src_lease.column<float>(f).data(), valid_rows, dst_lease.column<float>(f).data());
                }
            }
        }
    }

    // Stream Partition 3 (ColdSH) if old table had SH > 0; otherwise new Partition 3 stays lazy zero prototype.
    if (this->table_.partition_count() > 3) {
        const size_t old_sh = this->table_.layout().partitions[3].fields[0].arity;
        const size_t new_sh = SH_COUNTS[new_sh_degree];
        const size_t copy_sh = std::min(old_sh, new_sh);
        for (size_t page = 0; page < common_pages; ++page) {
            const size_t valid_rows = std::min(PAGE_ROWS, common_rows - page * PAGE_ROWS);
            auto src_lease = this->table_.pin_read_partition(3, page, storage::PinHint::Streaming);
            auto dst_lease = next.pin_write_partition(
                3, page, valid_rows == PAGE_ROWS && count == common_rows, storage::PinHint::Streaming
            );
            const float* src_ptr = src_lease.tuples<float>().data();
            float* dst_ptr = dst_lease.tuples<float>().data();
            for (size_t r = 0; r < valid_rows; ++r) {
                std::copy_n(src_ptr + r * old_sh, copy_sh, dst_ptr + r * new_sh);
                if (new_sh > copy_sh) {
                    std::fill_n(dst_ptr + r * new_sh + copy_sh, new_sh - copy_sh, 0.0f);
                }
            }
        }
    }

    this->table_ = std::move(next);
    this->sh_degree = new_sh_degree;
}

void Splat::clear() {
    this->table_.clear();
    this->block_offsets.clear();
    this->block_counts.clear();
    this->bounding_box = Eigen::AlignedBox3f();
}

SplatChunkReadView Splat::pin_read_chunk(
    size_t page_index, uint32_t column_mask, storage::PinHint hint
) const {
    if (page_index >= this->page_count()) {
        throw std::out_of_range("Splat page index out of range");
    }
    const size_t start_row = this->page_row_offset(page_index);
    const size_t count = this->page_row_count(page_index);
    storage::PartitionReadLease hot;
    storage::PartitionReadLease shape;
    storage::PartitionReadLease color;
    storage::PartitionReadLease sh;
    if ((column_mask & ColHot) != 0) {
        hot = this->table_.pin_read_partition(0, page_index, hint);
    }
    if ((column_mask & ColShape) != 0) {
        shape = this->table_.pin_read_partition(1, page_index, hint);
    }
    if ((column_mask & ColColor) != 0) {
        color = this->table_.pin_read_partition(2, page_index, hint);
    }
    if ((column_mask & ColSH) != 0 && this->sh_degree > 0 && this->table_.partition_count() > 3) {
        sh = this->table_.pin_read_partition(3, page_index, hint);
    }
    return SplatChunkReadView(
        start_row, count, this->sh_degree, std::move(hot), std::move(shape), std::move(color), std::move(sh)
    );
}

SplatChunkWriteView Splat::pin_write_chunk(
    size_t page_index, uint32_t column_mask, bool overwrite_full_page, storage::PinHint hint
) {
    if (page_index >= this->page_count()) {
        throw std::out_of_range("Splat page index out of range");
    }
    const size_t start_row = this->page_row_offset(page_index);
    const size_t count = this->page_row_count(page_index);
    storage::PartitionWriteLease hot;
    storage::PartitionWriteLease shape;
    storage::PartitionWriteLease color;
    storage::PartitionWriteLease sh;
    if ((column_mask & ColHot) != 0) {
        hot = this->table_.pin_write_partition(0, page_index, overwrite_full_page, hint);
    }
    if ((column_mask & ColShape) != 0) {
        shape = this->table_.pin_write_partition(1, page_index, overwrite_full_page, hint);
    }
    if ((column_mask & ColColor) != 0) {
        color = this->table_.pin_write_partition(2, page_index, overwrite_full_page, hint);
    }
    if ((column_mask & ColSH) != 0 && this->sh_degree > 0 && this->table_.partition_count() > 3) {
        sh = this->table_.pin_write_partition(3, page_index, overwrite_full_page, hint);
    }
    return SplatChunkWriteView(
        start_row, count, this->sh_degree, std::move(hot), std::move(shape), std::move(color), std::move(sh)
    );
}

Gaussian Splat::get(size_t index) const {
    if (index >= this->size()) {
        throw std::out_of_range("Splat index out of range");
    }
    return this->pin_read_chunk(index >> PAGE_SHIFT, ColAll).get(index & PAGE_MASK);
}

void Splat::set(size_t index, const Gaussian& point) {
    if (index >= this->size()) {
        throw std::out_of_range("Splat index out of range");
    }
    this->pin_write_chunk(index >> PAGE_SHIFT, ColAll, false).set(index & PAGE_MASK, point);
}

float Splat::attribute(size_t index, size_t attr) const {
    if (index >= this->size()) {
        throw std::out_of_range("Splat index out of range");
    }
    if (attr >= this->attribute_count()) {
        throw std::out_of_range("Splat attribute index out of range");
    }
    const uint32_t mask = attribute_column_mask(attr);
    return this->pin_read_chunk(index >> PAGE_SHIFT, mask).attribute(index & PAGE_MASK, attr);
}

void Splat::set_attribute(size_t index, size_t attr, float value) {
    if (index >= this->size()) {
        throw std::out_of_range("Splat index out of range");
    }
    if (attr >= this->attribute_count()) {
        throw std::out_of_range("Splat attribute index out of range");
    }
    const uint32_t mask = attribute_column_mask(attr);
    this->pin_write_chunk(index >> PAGE_SHIFT, mask, false).set_attribute(index & PAGE_MASK, attr, value);
}

Eigen::Vector3f Splat::mean(size_t index) const {
    if (index >= this->size()) {
        throw std::out_of_range("Splat index out of range");
    }
    const auto chunk = this->pin_read_chunk(index >> PAGE_SHIFT, ColHot);
    const size_t local = index & PAGE_MASK;
    return Eigen::Vector3f(chunk.x()[local], chunk.y()[local], chunk.z()[local]);
}

void Splat::set_mean(size_t index, const Eigen::Vector3f& value) {
    if (index >= this->size()) {
        throw std::out_of_range("Splat index out of range");
    }
    auto chunk = this->pin_write_chunk(index >> PAGE_SHIFT, ColHot, false);
    const size_t local = index & PAGE_MASK;
    chunk.x()[local] = value.x();
    chunk.y()[local] = value.y();
    chunk.z()[local] = value.z();
}

Eigen::Vector3f Splat::scale(size_t index) const {
    if (index >= this->size()) {
        throw std::out_of_range("Splat index out of range");
    }
    const auto chunk = this->pin_read_chunk(index >> PAGE_SHIFT, ColShape);
    const size_t local = index & PAGE_MASK;
    return Eigen::Vector3f(chunk.scale_x()[local], chunk.scale_y()[local], chunk.scale_z()[local]);
}

void Splat::set_scale(size_t index, const Eigen::Vector3f& value) {
    if (index >= this->size()) {
        throw std::out_of_range("Splat index out of range");
    }
    auto chunk = this->pin_write_chunk(index >> PAGE_SHIFT, ColShape, false);
    const size_t local = index & PAGE_MASK;
    chunk.scale_x()[local] = value.x();
    chunk.scale_y()[local] = value.y();
    chunk.scale_z()[local] = value.z();
}

Eigen::Quaternionf Splat::rotation(size_t index) const {
    if (index >= this->size()) {
        throw std::out_of_range("Splat index out of range");
    }
    const auto chunk = this->pin_read_chunk(index >> PAGE_SHIFT, ColShape);
    const size_t local = index & PAGE_MASK;
    Eigen::Quaternionf q;
    q.coeffs() = Eigen::Vector4f(
        chunk.quat_x()[local], chunk.quat_y()[local], chunk.quat_z()[local], chunk.quat_w()[local]
    );
    return q;
}

void Splat::set_rotation(size_t index, const Eigen::Quaternionf& value) {
    if (index >= this->size()) {
        throw std::out_of_range("Splat index out of range");
    }
    auto chunk = this->pin_write_chunk(index >> PAGE_SHIFT, ColShape, false);
    const size_t local = index & PAGE_MASK;
    const auto coeffs = value.coeffs();
    chunk.quat_x()[local] = coeffs[0];
    chunk.quat_y()[local] = coeffs[1];
    chunk.quat_z()[local] = coeffs[2];
    chunk.quat_w()[local] = coeffs[3];
}

float Splat::opacity(size_t index) const {
    if (index >= this->size()) {
        throw std::out_of_range("Splat index out of range");
    }
    return this->pin_read_chunk(index >> PAGE_SHIFT, ColHot).alpha()[index & PAGE_MASK];
}

void Splat::set_opacity(size_t index, float value) {
    if (index >= this->size()) {
        throw std::out_of_range("Splat index out of range");
    }
    this->pin_write_chunk(index >> PAGE_SHIFT, ColHot, false).alpha()[index & PAGE_MASK] = value;
}

void Splat::limit_sh_degree(uint32_t maximum) {
    const uint32_t degree = std::min(this->sh_degree, maximum);
    if (degree == this->sh_degree) {
        return;
    }
    if (this->empty()) {
        this->sh_degree = degree;
        if (this->table_.partition_count() > 0) {
            this->table_ = storage::TieredTable(make_splat_schema(degree), 0, this->table_.cache());
        }
        return;
    }
    if (degree == 0) {
        // O(1) cold SH partition drop with zero touch on Partitions 0..2.
        this->table_.drop_tail_partitions(3);
        this->sh_degree = 0;
        return;
    }

    // 0 < degree < this->sh_degree: share Partitions 0..2 in O(pages), stream only truncated Partition 3.
    storage::TieredTable next(make_splat_schema(degree), this->size(), this->table_.cache());
    const size_t pages = this->page_count();
    for (size_t part = 0; part < 3; ++part) {
        for (size_t page = 0; page < pages; ++page) {
            next.set_shared_page_block(part, page, this->table_.share_page_block(part, page));
        }
    }
    const size_t old_sh = SH_COUNTS[this->sh_degree];
    const size_t new_sh = SH_COUNTS[degree];
    for (size_t page = 0; page < pages; ++page) {
        auto src = this->table_.pin_read_partition(3, page, storage::PinHint::Streaming);
        auto dst = next.pin_write_partition(3, page, true, storage::PinHint::Streaming);
        const float* src_ptr = src.tuples<float>().data();
        float* dst_ptr = dst.tuples<float>().data();
        const size_t rows = src.rows();
        for (size_t i = 0; i < rows; ++i) {
            std::copy_n(src_ptr + i * old_sh, new_sh, dst_ptr + i * new_sh);
        }
    }
    this->table_ = std::move(next);
    this->sh_degree = degree;
}

Splat Splat::select(std::span<const uint32_t> indices) const& {
    const auto profile = classify_selection_indices(indices, this->size());
    if (indices.empty()) {
        return Splat(0, this->sh_degree, this->table_.cache());
    }
    if (profile.is_identity) {
        Splat output;
        output.sh_degree = this->sh_degree;
        output.table_ = this->table_;
        output.restore_default_tiers();
        return output;
    }
    return select_out_of_core(*this, nullptr, indices, profile.non_decreasing);
}

Splat Splat::select(std::span<const uint32_t> indices) && {
    const auto profile = classify_selection_indices(indices, this->size());
    if (indices.empty()) {
        auto cache = this->table_.cache();
        const uint32_t degree = this->sh_degree;
        this->clear();
        return Splat(0, degree, std::move(cache));
    }
    if (profile.is_identity) {
        this->restore_default_tiers();
        this->block_offsets.clear();
        this->block_counts.clear();
        this->bounding_box = Eigen::AlignedBox3f();
        return std::move(*this);
    }
    if (profile.strictly_increasing) {
        // Strictly increasing implies indices[i] >= i for all i, so we can compact in-place
        // partition-by-partition preserving PageControlBlock identity with 1.0x peak memory.
        const size_t dst_pages = (indices.size() + PAGE_ROWS - 1) / PAGE_ROWS;
        const size_t part_count = this->table_.partition_count();
        for (size_t part = part_count; part-- > 0;) {
            const auto& plan = this->table_.layout().partitions[part];
            size_t cached_src_page = SIZE_MAX;
            storage::PartitionReadLease src_lease;
            for (size_t dst_page = 0; dst_page < dst_pages; ++dst_page) {
                const size_t dst_start = dst_page * PAGE_ROWS;
                const size_t dst_rows = std::min(PAGE_ROWS, indices.size() - dst_start);
                bool page_identity = true;
                for (size_t i = 0; i < dst_rows; ++i) {
                    if (indices[dst_start + i] != dst_start + i) {
                        page_identity = false;
                        break;
                    }
                }
                if (page_identity) {
                    continue;
                }
                if (cached_src_page == dst_page) {
                    src_lease.reset();
                    cached_src_page = SIZE_MAX;
                }
                auto dst_lease = this->table_.pin_write_partition(part, dst_page, false, storage::PinHint::Streaming);
                for (size_t i = 0; i < dst_rows; ++i) {
                    const size_t dst_row = dst_start + i;
                    const size_t src_row = indices[dst_row];
                    if (src_row == dst_row) {
                        continue;
                    }
                    const size_t src_page = src_row >> PAGE_SHIFT;
                    const size_t src_local = src_row & PAGE_MASK;
                    if (src_page == dst_page) {
                        copy_partition_row_in_page(plan, dst_lease, src_local, i);
                    } else {
                        if (src_page != cached_src_page) {
                            src_lease.reset();
                            src_lease = this->table_.pin_read_partition(part, src_page, storage::PinHint::Streaming);
                            cached_src_page = src_page;
                        }
                        copy_partition_row(plan, src_lease, src_local, dst_lease, i);
                    }
                }
            }
        }
        this->table_.resize(indices.size());
        this->block_offsets.clear();
        this->block_counts.clear();
        this->bounding_box = Eigen::AlignedBox3f();
        return std::move(*this);
    }

    return select_out_of_core(*this, this, indices, profile.non_decreasing);
}

void Splat::prepare_lod() {
    this->bounding_box = Eigen::AlignedBox3f();
    const float eps = std::numeric_limits<float>::epsilon();
    const size_t pages = this->page_count();
    if (pages == 0) {
        return;
    }

    auto valid_scale = [](float v) noexcept { return std::isfinite(v) && v > 0.0f; };

    auto process_page = [&](size_t page) -> Eigen::AlignedBox3f {
        bool invalid_alpha = false;
        bool invalid_scale = false;
        Eigen::AlignedBox3f page_box;
        {
            const auto chunk = this->pin_read_chunk(page, ColGeometry, storage::PinHint::Streaming);
            const size_t n = chunk.count();
            const auto xs = chunk.x();
            const auto ys = chunk.y();
            const auto zs = chunk.z();
            const auto alphas = chunk.alpha();
            const auto sxs = chunk.scale_x();
            const auto sys = chunk.scale_y();
            const auto szs = chunk.scale_z();
            const auto qxs = chunk.quat_x();
            const auto qys = chunk.quat_y();
            const auto qzs = chunk.quat_z();
            const auto qws = chunk.quat_w();
            for (size_t i = 0; i < n; ++i) {
                if (!std::isfinite(alphas[i])) {
                    invalid_alpha = true;
                }
                const bool ok_x = valid_scale(sxs[i]);
                const bool ok_y = valid_scale(sys[i]);
                const bool ok_z = valid_scale(szs[i]);
                if (!ok_x || !ok_y || !ok_z) {
                    invalid_scale = true;
                }
                const Eigen::Vector3f mean(xs[i], ys[i], zs[i]);
                if (mean.allFinite()) {
                    const Eigen::Vector3f scale(ok_x ? sxs[i] : eps, ok_y ? sys[i] : eps, ok_z ? szs[i] : eps);
                    Eigen::Quaternionf rot;
                    rot.coeffs() = Eigen::Vector4f(qxs[i], qys[i], qzs[i], qws[i]);
                    page_box.extend(Gaussian::bounding_box(mean, scale, rot));
                }
            }
        }
        if (invalid_alpha || invalid_scale) {
            const uint32_t write_mask = (invalid_alpha ? ColHot : ColNone) | (invalid_scale ? ColShape : ColNone);
            auto chunk = this->pin_write_chunk(page, write_mask, false, storage::PinHint::Streaming);
            const size_t n = chunk.count();
            if (invalid_alpha) {
                auto alphas = chunk.alpha();
                for (size_t i = 0; i < n; ++i) {
                    if (!std::isfinite(alphas[i])) {
                        alphas[i] = 0.0f;
                    }
                }
            }
            if (invalid_scale) {
                auto sxs = chunk.scale_x();
                auto sys = chunk.scale_y();
                auto szs = chunk.scale_z();
                for (size_t i = 0; i < n; ++i) {
                    if (!valid_scale(sxs[i])) {
                        sxs[i] = eps;
                    }
                    if (!valid_scale(sys[i])) {
                        sys[i] = eps;
                    }
                    if (!valid_scale(szs[i])) {
                        szs[i] = eps;
                    }
                }
            }
        }
        return page_box;
    };

    const auto cache = this->table_.cache() ? this->table_.cache() : storage::TieredCache::current();
    auto& pool = utility::threading::default_pool();
    const uint32_t max_workers = static_cast<uint32_t>(std::min<size_t>(pool.thread_count(), pages));
    uint32_t workers = max_workers;
    if (workers > 1 && cache) {
        const auto& parts = this->table_.layout().partitions;
        const uint64_t geom_page_bytes =
            (parts.size() > 0 ? static_cast<uint64_t>(parts[0].page_byte_size) : 0ULL) +
            (parts.size() > 1 ? static_cast<uint64_t>(parts[1].page_byte_size) : 0ULL);
        workers = cache->budget().recommended_concurrency(std::max<uint64_t>(1, 2ULL * geom_page_bytes), max_workers);
    }

    if (workers <= 1) {
        for (size_t page = 0; page < pages; ++page) {
            this->bounding_box.extend(process_page(page));
        }
        return;
    }

    std::vector<Eigen::AlignedBox3f> page_boxes(pages);
    utility::threading::parallel_chunks(
        pages,
        1,
        [&](size_t begin, size_t end) {
            for (size_t page = begin; page < end; ++page) {
                page_boxes[page] = process_page(page);
            }
        },
        workers
    );
    for (size_t p = 0; p < pages; ++p) {
        this->bounding_box.extend(page_boxes[p]);
    }
}

void Splat::compute_bounding_box() {
    this->bounding_box = Eigen::AlignedBox3f();
    const size_t pages = this->page_count();
    if (pages == 0) {
        return;
    }

    auto scan_page = [&](size_t page) -> Eigen::AlignedBox3f {
        Eigen::AlignedBox3f page_box;
        const auto chunk = this->pin_read_chunk(page, ColGeometry, storage::PinHint::Streaming);
        const size_t n = chunk.count();
        const auto xs = chunk.x();
        const auto ys = chunk.y();
        const auto zs = chunk.z();
        const auto sxs = chunk.scale_x();
        const auto sys = chunk.scale_y();
        const auto szs = chunk.scale_z();
        const auto qxs = chunk.quat_x();
        const auto qys = chunk.quat_y();
        const auto qzs = chunk.quat_z();
        const auto qws = chunk.quat_w();
        for (size_t i = 0; i < n; ++i) {
            Eigen::Quaternionf rot;
            rot.coeffs() = Eigen::Vector4f(qxs[i], qys[i], qzs[i], qws[i]);
            page_box.extend(
                Gaussian::bounding_box(
                    Eigen::Vector3f(xs[i], ys[i], zs[i]), Eigen::Vector3f(sxs[i], sys[i], szs[i]), rot
                )
            );
        }
        return page_box;
    };

    const auto cache = this->table_.cache() ? this->table_.cache() : storage::TieredCache::current();
    auto& pool = utility::threading::default_pool();
    const uint32_t max_workers = static_cast<uint32_t>(std::min<size_t>(pool.thread_count(), pages));
    uint32_t workers = max_workers;
    if (workers > 1 && cache) {
        const auto& parts = this->table_.layout().partitions;
        const uint64_t geom_page_bytes =
            (parts.size() > 0 ? static_cast<uint64_t>(parts[0].page_byte_size) : 0ULL) +
            (parts.size() > 1 ? static_cast<uint64_t>(parts[1].page_byte_size) : 0ULL);
        workers = cache->budget().recommended_concurrency(std::max<uint64_t>(1, 2ULL * geom_page_bytes), max_workers);
    }

    if (workers <= 1) {
        for (size_t page = 0; page < pages; ++page) {
            this->bounding_box.extend(scan_page(page));
        }
        return;
    }

    std::vector<Eigen::AlignedBox3f> page_boxes(pages);
    utility::threading::parallel_chunks(
        pages,
        1,
        [&](size_t begin, size_t end) {
            for (size_t page = begin; page < end; ++page) {
                page_boxes[page] = scan_page(page);
            }
        },
        workers
    );
    for (size_t p = 0; p < pages; ++p) {
        this->bounding_box.extend(page_boxes[p]);
    }
}

void Splat::compute_compact_bounding_box() {
    this->bounding_box = Eigen::AlignedBox3f();
    const size_t n = this->size();
    if (n == 0) {
        return;
    }
    const auto cache = this->table_.cache() ? this->table_.cache() : storage::TieredCache::current();
    storage::ScopedReservation ref_res;
    const uint64_t ref_bytes = static_cast<uint64_t>(n) * sizeof(std::pair<uint32_t, float>);
    if (cache && ref_bytes >= (uint64_t { 1 } << 20)) {
        ref_res = cache->budget().reserve_compute(ref_bytes);
    }

    auto area_metric = [](float sx, float sy, float sz) noexcept -> float {
        constexpr float P = 1.6075f;
        const float ax = std::abs(sx);
        const float ay = std::abs(sy);
        const float az = std::abs(sz);
        return std::pow(ax * ay, P) + std::pow(ax * az, P) + std::pow(ay * az, P);
    };

    auto ref = std::make_unique_for_overwrite<std::pair<uint32_t, float>[]>(n);
    const size_t pages = this->page_count();
    auto& pool = utility::threading::default_pool();
    const size_t max_page_w =
        pages <= 1 ? size_t { 1 }
                   : (pool.owns_current_thread() ? std::min<size_t>(pages, 4)
                                                 : std::min<size_t>(pages, pool.thread_count()));
    const auto& parts = this->table_.layout().partitions;
    const uint64_t shape_page_bytes = parts.size() > 1 ? static_cast<uint64_t>(parts[1].page_byte_size) : 0ULL;
    const uint64_t geom_page_bytes =
        (parts.size() > 0 ? static_cast<uint64_t>(parts[0].page_byte_size) : 0ULL) + shape_page_bytes;

    uint32_t pass1_workers = static_cast<uint32_t>(max_page_w);
    if (pass1_workers > 1 && cache) {
        pass1_workers =
            cache->budget().recommended_concurrency(std::max<uint64_t>(1, shape_page_bytes), pass1_workers);
    }
    utility::threading::parallel_chunks(
        pages,
        1,
        [&](size_t pb, size_t pe) {
            auto* ref_ptr = ref.get();
            for (size_t page = pb; page < pe; ++page) {
                const auto chunk = this->pin_read_chunk(page, ColShape, storage::PinHint::Streaming);
                const size_t start = chunk.start_row();
                const size_t count = chunk.count();
                const auto sxs = chunk.scale_x();
                const auto sys = chunk.scale_y();
                const auto szs = chunk.scale_z();
                for (size_t i = 0; i < count; ++i) {
                    ref_ptr[start + i] = { static_cast<uint32_t>(start + i), area_metric(sxs[i], sys[i], szs[i]) };
                }
            }
        },
        pass1_workers
    );

    size_t needed = static_cast<size_t>(static_cast<double>(n) * 0.95);
    if (needed == 0) {
        needed = n;
    }
    if (needed < n) {
        auto cmp_area = [](const std::pair<uint32_t, float>& a, const std::pair<uint32_t, float>& b) noexcept {
            const bool a_nan = std::isnan(a.second);
            const bool b_nan = std::isnan(b.second);
            if (a_nan != b_nan) {
                return !a_nan;
            }
            if (a.second != b.second) {
                return a.second < b.second;
            }
            return a.first < b.first;
        };
        std::nth_element(ref.get(), ref.get() + static_cast<std::ptrdiff_t>(needed), ref.get() + n, cmp_area);
    }

    if (pages == 1) {
        const auto chunk = this->pin_read_chunk(0, ColGeometry, storage::PinHint::Streaming);
        const auto xs = chunk.x();
        const auto ys = chunk.y();
        const auto zs = chunk.z();
        const auto sxs = chunk.scale_x();
        const auto sys = chunk.scale_y();
        const auto szs = chunk.scale_z();
        const auto qxs = chunk.quat_x();
        const auto qys = chunk.quat_y();
        const auto qzs = chunk.quat_z();
        const auto qws = chunk.quat_w();
        const auto* ref_ptr = ref.get();
        for (size_t i = 0; i < needed; ++i) {
            const uint32_t idx = ref_ptr[i].first;
            Eigen::Quaternionf rot;
            rot.coeffs() = Eigen::Vector4f(qxs[idx], qys[idx], qzs[idx], qws[idx]);
            this->bounding_box.extend(
                Gaussian::bounding_box(
                    Eigen::Vector3f(xs[idx], ys[idx], zs[idx]), Eigen::Vector3f(sxs[idx], sys[idx], szs[idx]), rot
                )
            );
        }
        return;
    }

    // Multi-page: record kept rows in a compact bitset (N/8 bytes) and free `ref` before Pass 2
    // so Pass 2 streams ColGeometry pages sequentially with zero random page faults.
    std::vector<uint64_t> kept((n + 63) / 64, 0);
    {
        const auto* ref_ptr = ref.get();
        for (size_t i = 0; i < needed; ++i) {
            const uint32_t idx = ref_ptr[i].first;
            kept[idx >> 6] |= (uint64_t { 1 } << (idx & 63));
        }
    }
    ref.reset();
    ref_res.release();

    uint32_t pass2_workers = static_cast<uint32_t>(max_page_w);
    if (pass2_workers > 1 && cache) {
        pass2_workers =
            cache->budget().recommended_concurrency(std::max<uint64_t>(1, geom_page_bytes), pass2_workers);
    }

    auto scan_kept_page = [&](size_t page) -> Eigen::AlignedBox3f {
        Eigen::AlignedBox3f page_box;
        const auto chunk = this->pin_read_chunk(page, ColGeometry, storage::PinHint::Streaming);
        const size_t start = chunk.start_row();
        const size_t count = chunk.count();
        const auto xs = chunk.x();
        const auto ys = chunk.y();
        const auto zs = chunk.z();
        const auto sxs = chunk.scale_x();
        const auto sys = chunk.scale_y();
        const auto szs = chunk.scale_z();
        const auto qxs = chunk.quat_x();
        const auto qys = chunk.quat_y();
        const auto qzs = chunk.quat_z();
        const auto qws = chunk.quat_w();
        for (size_t i = 0; i < count; ++i) {
            const size_t global_idx = start + i;
            if ((kept[global_idx >> 6] & (uint64_t { 1 } << (global_idx & 63))) == 0) {
                continue;
            }
            Eigen::Quaternionf rot;
            rot.coeffs() = Eigen::Vector4f(qxs[i], qys[i], qzs[i], qws[i]);
            page_box.extend(
                Gaussian::bounding_box(
                    Eigen::Vector3f(xs[i], ys[i], zs[i]), Eigen::Vector3f(sxs[i], sys[i], szs[i]), rot
                )
            );
        }
        return page_box;
    };

    if (pass2_workers <= 1) {
        for (size_t page = 0; page < pages; ++page) {
            this->bounding_box.extend(scan_kept_page(page));
        }
        return;
    }

    std::vector<Eigen::AlignedBox3f> page_boxes(pages);
    utility::threading::parallel_chunks(
        pages,
        1,
        [&](size_t pb, size_t pe) {
            for (size_t page = pb; page < pe; ++page) {
                page_boxes[page] = scan_kept_page(page);
            }
        },
        pass2_workers
    );
    for (size_t page = 0; page < pages; ++page) {
        this->bounding_box.extend(page_boxes[page]);
    }
}

void AttributeView::copy_range(
    size_t start_row, size_t count, std::span<float> out, storage::PinHint hint
) const {
    const size_t current_size = this->size();
    if (count > out.size() || start_row > current_size || count > current_size - start_row) {
        throw std::out_of_range("AttributeView copy_range out of range");
    }
    if (count == 0) {
        return;
    }
    if (this->splat_ == nullptr) {
        if (this->stride_ == 1) {
            std::copy_n(this->values_.data() + start_row, count, out.data());
        } else {
            for (size_t i = 0; i < count; ++i) {
                out[i] = this->values_[(start_row + i) * this->stride_];
            }
        }
        return;
    }
    if (this->attribute_ >= this->splat_->attribute_count()) {
        throw std::out_of_range("Splat attribute index out of range");
    }
    const uint32_t mask = attribute_column_mask(this->attribute_);
    size_t copied = 0;
    while (copied < count) {
        const size_t row = start_row + copied;
        const size_t page = row >> Splat::PAGE_SHIFT;
        const size_t local = row & Splat::PAGE_MASK;
        const auto chunk = this->splat_->pin_read_chunk(page, mask, hint);
        const size_t take = std::min(count - copied, chunk.count() - local);
        if (this->attribute_ < ShOffset) {
            const auto col = scalar_column(chunk, this->attribute_);
            std::copy_n(col.data() + local, take, out.data() + copied);
        } else {
            const size_t sh_index = this->attribute_ - ShOffset;
            const size_t sh_stride = chunk.sh_count();
            const auto sh_data = chunk.sh_rest();
            for (size_t i = 0; i < take; ++i) {
                out[copied + i] = sh_data[(local + i) * sh_stride + sh_index];
            }
        }
        copied += take;
    }
}

Splat combine(std::vector<Splat>&& source, bool minimum_sh) {
    uint32_t degree = minimum_sh ? MAX_SH_DEGREE : 0;
    size_t total_count = 0;
    std::shared_ptr<storage::TieredCache> cache;
    std::vector<size_t> block_offsets;
    std::vector<size_t> block_counts;
    std::vector<size_t> active_sources;
    std::vector<size_t> cum_offsets;
    block_offsets.reserve(source.size());
    block_counts.reserve(source.size());
    active_sources.reserve(source.size());
    cum_offsets.reserve(source.size() + 1);
    cum_offsets.push_back(0);

    for (size_t i = 0; i < source.size(); ++i) {
        const auto& part = source[i];
        if (part.size() > std::numeric_limits<uint32_t>::max() - total_count) {
            throw std::runtime_error("Combined splat count exceeds the supported range");
        }
        block_offsets.push_back(total_count);
        block_counts.push_back(part.size());
        total_count += part.size();
        degree = minimum_sh ? std::min(degree, part.sh_degree) : std::max(degree, part.sh_degree);
        if (!cache && part.table().cache()) {
            cache = part.table().cache();
        }
        if (!part.empty()) {
            active_sources.push_back(i);
            cum_offsets.push_back(total_count);
        }
    }

    const uint32_t output_degree = source.empty() ? 0 : degree;
    if (total_count == 0) {
        Splat output(0, output_degree, std::move(cache));
        output.block_offsets = std::move(block_offsets);
        output.block_counts = std::move(block_counts);
        return output;
    }

    if (active_sources.size() == 1) {
        Splat output = std::move(source[active_sources[0]]);
        output.restore_default_tiers();
        if (output.sh_degree > output_degree) {
            output.limit_sh_degree(output_degree);
        } else if (output.sh_degree < output_degree) {
            output.resize(output.size(), output_degree);
        }
        output.block_offsets = std::move(block_offsets);
        output.block_counts = std::move(block_counts);
        output.bounding_box = Eigen::AlignedBox3f();
        return output;
    }

    Splat output(total_count, output_degree, cache);
    const size_t dst_pages = output.page_count();
    const size_t dst_part_count = output.table().partition_count();
    const auto active_cache = output.table().cache() ? output.table().cache() : storage::TieredCache::current();

    // Drop any source tail partitions unused by output_degree (e.g., ColdSH when minimum_sh drops to 0).
    for (size_t idx : active_sources) {
        if (source[idx].table().partition_count() > dst_part_count) {
            source[idx].table().drop_tail_partitions(dst_part_count);
        }
    }

    auto& pool = utility::threading::default_pool();
    const uint32_t max_workers = static_cast<uint32_t>(std::min<size_t>(pool.thread_count(), dst_pages));

    for (size_t part = dst_part_count; part-- > 0;) {
        const auto& dst_plan = output.table().layout().partitions[part];
        const bool is_sh_part = (part == 3);
        const size_t dst_sh = is_sh_part ? output.sh_count() : 0;

        auto fill_dst_page = [&](size_t dst_page) {
            const size_t dst_start = dst_page * Splat::PAGE_ROWS;
            const size_t dst_rows = output.page_row_count(dst_page);
            const size_t dst_end = dst_start + dst_rows;

            const auto it = std::upper_bound(cum_offsets.begin(), cum_offsets.end(), dst_start);
            size_t s_idx = static_cast<size_t>(it - cum_offsets.begin()) - 1;

            // Zero-copy page splice fast path when an entire destination page comes from a single
            // page-aligned source with identical SH layout and TieredCache.
            {
                const Splat& src = source[active_sources[s_idx]];
                const size_t src_off = dst_start - cum_offsets[s_idx];
                const bool single_source = (dst_end <= cum_offsets[s_idx + 1]);
                const bool src_aligned = (src_off & Splat::PAGE_MASK) == 0;
                const bool src_has_part = part < src.table().partition_count();
                const bool same_sh_layout = !is_sh_part || (src_has_part && src.sh_degree == output.sh_degree);
                const bool same_cache = (output.table().cache() == src.table().cache());
                if (single_source && src_aligned && same_sh_layout && same_cache) {
                    const size_t src_page = src_off >> Splat::PAGE_SHIFT;
                    if (src.page_row_count(src_page) == dst_rows &&
                        src.table().page_capacity_rows(part, src_page) >= dst_rows) {
                        output.table().set_shared_page_block(
                            part, dst_page, src.table().share_page_block(part, src_page)
                        );
                        return;
                    }
                }
            }

            if (is_sh_part) {
                bool any_src_has_sh = false;
                for (size_t k = s_idx; k < active_sources.size() && cum_offsets[k] < dst_end; ++k) {
                    if (part < source[active_sources[k]].table().partition_count()) {
                        any_src_has_sh = true;
                        break;
                    }
                }
                if (!any_src_has_sh) {
                    return; // Fresh lazy zero prototype page needs no write.
                }
            }

            auto dst_lease = output.table().pin_write_partition(part, dst_page, true, storage::PinHint::Streaming);
            size_t dst_local = 0;

            for (; dst_local < dst_rows; ++s_idx) {
                const Splat& src = source[active_sources[s_idx]];
                const size_t src_begin = (dst_start + dst_local) - cum_offsets[s_idx];
                const size_t src_avail = cum_offsets[s_idx + 1] - (dst_start + dst_local);
                const size_t take_from_src = std::min(dst_rows - dst_local, src_avail);

                const bool src_has_part = part < src.table().partition_count();
                if (is_sh_part && !src_has_part) {
                    std::fill_n(
                        dst_lease.tuples<float>().data() + dst_local * dst_sh,
                        take_from_src * dst_sh,
                        0.0f
                    );
                    dst_local += take_from_src;
                    continue;
                }

                const size_t src_sh = is_sh_part ? src.sh_count() : 0;
                const size_t copy_sh = std::min(dst_sh, src_sh);
                size_t copied = 0;
                while (copied < take_from_src) {
                    const size_t src_row = src_begin + copied;
                    const size_t src_page = src_row >> Splat::PAGE_SHIFT;
                    const size_t src_local = src_row & Splat::PAGE_MASK;
                    auto src_lease = src.table().pin_read_partition(part, src_page, storage::PinHint::Streaming);
                    const size_t take = std::min(take_from_src - copied, src_lease.rows() - src_local);

                    if (dst_plan.layout == storage::AccessPattern::ColumnarSoA) {
                        for (size_t f = 0; f < dst_plan.fields.size(); ++f) {
                            std::copy_n(
                                src_lease.column<float>(f).data() + src_local,
                                take,
                                dst_lease.column<float>(f).data() + dst_local
                            );
                        }
                    } else if (src_sh == dst_sh) {
                        std::copy_n(
                            src_lease.tuples<float>().data() + src_local * src_sh,
                            take * dst_sh,
                            dst_lease.tuples<float>().data() + dst_local * dst_sh
                        );
                    } else {
                        const float* src_ptr = src_lease.tuples<float>().data() + src_local * src_sh;
                        float* dst_ptr = dst_lease.tuples<float>().data() + dst_local * dst_sh;
                        for (size_t r = 0; r < take; ++r) {
                            std::copy_n(src_ptr + r * src_sh, copy_sh, dst_ptr + r * dst_sh);
                            if (dst_sh > copy_sh) {
                                std::fill_n(dst_ptr + r * dst_sh + copy_sh, dst_sh - copy_sh, 0.0f);
                            }
                        }
                    }
                    dst_local += take;
                    copied += take;
                }
            }
        };

        uint32_t workers = max_workers;
        if (workers > 1 && active_cache) {
            const uint64_t per_worker_bytes =
                2ULL * static_cast<uint64_t>(std::max<size_t>(1, dst_plan.page_byte_size));
            workers = active_cache->budget().recommended_concurrency(per_worker_bytes, max_workers);
        }

        utility::threading::parallel_chunks(
            dst_pages,
            1,
            [&](size_t begin, size_t end) {
                for (size_t dst_page = begin; dst_page < end; ++dst_page) {
                    fill_dst_page(dst_page);
                }
            },
            workers
        );

        // Drop finished source partition early so memory is reclaimed before the next partition.
        for (size_t idx : active_sources) {
            auto& src = source[idx];
            if (part < src.table().partition_count()) {
                if (part > 0) {
                    src.table().drop_tail_partitions(part);
                } else {
                    src.clear();
                }
            }
        }
    }

    output.restore_default_tiers();
    output.block_offsets = std::move(block_offsets);
    output.block_counts = std::move(block_counts);
    output.bounding_box = Eigen::AlignedBox3f();
    return output;
}

Eigen::AlignedBox3f bounds(const Splat& data) {
    // Empty center bounds historically serialize as two zero vectors.
    Eigen::AlignedBox3f result(Eigen::Vector3f::Zero(), Eigen::Vector3f::Zero());
    if (data.empty()) {
        return result;
    }

    struct PageBounds {
        float min_x = std::numeric_limits<float>::infinity();
        float min_y = std::numeric_limits<float>::infinity();
        float min_z = std::numeric_limits<float>::infinity();
        float max_x = -std::numeric_limits<float>::infinity();
        float max_y = -std::numeric_limits<float>::infinity();
        float max_z = -std::numeric_limits<float>::infinity();
    };

    auto scan_page = [&](size_t page) -> PageBounds {
        PageBounds pb;
        const auto chunk = data.pin_read_chunk(page, ColHot, storage::PinHint::Streaming);
        const size_t n = chunk.count();
        const auto xs = chunk.x();
        const auto ys = chunk.y();
        const auto zs = chunk.z();
        for (size_t i = 0; i < n; ++i) {
            const float vx = xs[i];
            const float vy = ys[i];
            const float vz = zs[i];
            if (vx < pb.min_x) {
                pb.min_x = vx;
            }
            if (vx > pb.max_x) {
                pb.max_x = vx;
            }
            if (vy < pb.min_y) {
                pb.min_y = vy;
            }
            if (vy > pb.max_y) {
                pb.max_y = vy;
            }
            if (vz < pb.min_z) {
                pb.min_z = vz;
            }
            if (vz > pb.max_z) {
                pb.max_z = vz;
            }
        }
        return pb;
    };

    const size_t pages = data.page_count();
    const auto cache = data.table().cache() ? data.table().cache() : storage::TieredCache::current();
    auto& pool = utility::threading::default_pool();
    const uint32_t max_workers = static_cast<uint32_t>(std::min<size_t>(pool.thread_count(), pages));
    uint32_t workers = max_workers;
    if (workers > 1 && cache) {
        const auto& parts = data.table().layout().partitions;
        const uint64_t hot_page_bytes = !parts.empty() ? static_cast<uint64_t>(parts[0].page_byte_size) : 0ULL;
        workers = cache->budget().recommended_concurrency(hot_page_bytes, max_workers);
    }

    PageBounds total;
    auto merge_bounds = [&](const PageBounds& pb) {
        if (pb.min_x < total.min_x) {
            total.min_x = pb.min_x;
        }
        if (pb.max_x > total.max_x) {
            total.max_x = pb.max_x;
        }
        if (pb.min_y < total.min_y) {
            total.min_y = pb.min_y;
        }
        if (pb.max_y > total.max_y) {
            total.max_y = pb.max_y;
        }
        if (pb.min_z < total.min_z) {
            total.min_z = pb.min_z;
        }
        if (pb.max_z > total.max_z) {
            total.max_z = pb.max_z;
        }
    };

    if (workers <= 1) {
        for (size_t page = 0; page < pages; ++page) {
            merge_bounds(scan_page(page));
        }
    } else {
        std::vector<PageBounds> page_bounds(pages);
        utility::threading::parallel_chunks(
            pages,
            1,
            [&](size_t begin, size_t end) {
                for (size_t page = begin; page < end; ++page) {
                    page_bounds[page] = scan_page(page);
                }
            },
            workers
        );
        // Deterministic page-order reduction.
        for (size_t page = 0; page < pages; ++page) {
            merge_bounds(page_bounds[page]);
        }
    }

    result.min() = Eigen::Vector3f(total.min_x, total.min_y, total.min_z);
    result.max() = Eigen::Vector3f(total.max_x, total.max_y, total.max_z);
    return result;
}

Eigen::AlignedBox3f bounds(const Splat& data, std::span<const uint32_t> indices) {
    Eigen::AlignedBox3f result(Eigen::Vector3f::Zero(), Eigen::Vector3f::Zero());
    if (indices.empty()) {
        return result;
    }
    float min_x = std::numeric_limits<float>::infinity();
    float min_y = std::numeric_limits<float>::infinity();
    float min_z = std::numeric_limits<float>::infinity();
    float max_x = -std::numeric_limits<float>::infinity();
    float max_y = -std::numeric_limits<float>::infinity();
    float max_z = -std::numeric_limits<float>::infinity();

    HotPointCursor cursor(data);
    for (uint32_t index : indices) {
        const auto p = cursor.at(index);
        if (p.x() < min_x) {
            min_x = p.x();
        }
        if (p.x() > max_x) {
            max_x = p.x();
        }
        if (p.y() < min_y) {
            min_y = p.y();
        }
        if (p.y() > max_y) {
            max_y = p.y();
        }
        if (p.z() < min_z) {
            min_z = p.z();
        }
        if (p.z() > max_z) {
            max_z = p.z();
        }
    }
    result.min() = Eigen::Vector3f(min_x, min_y, min_z);
    result.max() = Eigen::Vector3f(max_x, max_y, max_z);
    return result;
}

Eigen::AlignedBox3f dense_bounds(const Splat& data, float ratio) {
    auto result = bounds(data);
    if (data.empty() || ratio >= 1.0f) {
        return result;
    }
    constexpr int32_t BIN_COUNT = 65535;
    std::array<std::vector<uint64_t>, 3> bins;
    Eigen::Vector3f scale;
    std::array<int32_t, 3> start { 0, 0, 0 };
    std::array<int32_t, 3> end { BIN_COUNT - 1, BIN_COUNT - 1, BIN_COUNT - 1 };
    for (size_t axis = 0; axis < 3; ++axis) {
        const float span = result.max()[axis] - result.min()[axis];
        if (!std::isfinite(span)) {
            return result;
        }
        bins[axis].resize(BIN_COUNT, 0);
        scale[axis] = BIN_COUNT / std::max(span, 1e-9f);
    }

    auto accumulate_page = [&]<std::unsigned_integral BinT>(size_t page, std::array<std::vector<BinT>, 3>& target_bins) {
        const auto chunk = data.pin_read_chunk(page, ColHot, storage::PinHint::Streaming);
        const size_t n = chunk.count();
        const std::array<std::span<const float>, 3> axes { chunk.x(), chunk.y(), chunk.z() };
        for (size_t axis = 0; axis < 3; ++axis) {
            const float lo = result.min()[axis];
            const float s = scale[axis];
            auto& axis_bins = target_bins[axis];
            const float* values = axes[axis].data();
            for (size_t i = 0; i < n; ++i) {
                const float scaled = (values[i] - lo) * s;
                if (!std::isfinite(scaled)) {
                    continue;
                }
                const auto bin = static_cast<int32_t>(scaled);
                // The original typed array does not count a point in the upper endpoint bin.
                if (bin >= 0 && bin < BIN_COUNT) {
                    ++axis_bins[bin];
                }
            }
        }
    };

    const size_t pages = data.page_count();
    const auto cache = data.table().cache() ? data.table().cache() : storage::TieredCache::current();
    auto& pool = utility::threading::default_pool();
    const uint32_t max_workers = static_cast<uint32_t>(std::min<size_t>(pool.thread_count(), pages));
    uint32_t workers = max_workers;
    constexpr uint64_t HIST_BYTES = 3ULL * static_cast<uint64_t>(BIN_COUNT) * sizeof(uint32_t);
    if (workers > 1 && cache) {
        const auto& parts = data.table().layout().partitions;
        const uint64_t hot_page_bytes = !parts.empty() ? static_cast<uint64_t>(parts[0].page_byte_size) : 0ULL;
        workers = cache->budget().recommended_concurrency(hot_page_bytes + HIST_BYTES, max_workers);
    }

    if (workers <= 1) {
        for (size_t page = 0; page < pages; ++page) {
            accumulate_page(page, bins);
        }
    } else {
        storage::ScopedReservation hist_res;
        const uint64_t extra_hist_bytes = static_cast<uint64_t>(workers - 1) * HIST_BYTES;
        if (cache && extra_hist_bytes >= (uint64_t { 1 } << 20)) {
            hist_res = cache->budget().reserve_compute(extra_hist_bytes);
        }
        std::vector<std::array<std::vector<uint32_t>, 3>> worker_bins(workers - 1);
        std::atomic<size_t> next_page { 0 };
        utility::threading::parallel_chunks(
            workers,
            1,
            [&](size_t wb, size_t we) {
                for (size_t w = wb; w < we; ++w) {
                    if (w == 0) {
                        for (size_t page = next_page.fetch_add(1, std::memory_order_relaxed); page < pages;
                            page = next_page.fetch_add(1, std::memory_order_relaxed)) {
                            accumulate_page(page, bins);
                        }
                    } else {
                        auto& local_bins = worker_bins[w - 1];
                        for (size_t axis = 0; axis < 3; ++axis) {
                            local_bins[axis].assign(BIN_COUNT, 0u);
                        }
                        for (size_t page = next_page.fetch_add(1, std::memory_order_relaxed); page < pages;
                            page = next_page.fetch_add(1, std::memory_order_relaxed)) {
                            accumulate_page(page, local_bins);
                        }
                    }
                }
            },
            workers
        );
        for (const auto& local_bins : worker_bins) {
            for (size_t axis = 0; axis < 3; ++axis) {
                uint64_t* dst = bins[axis].data();
                const uint32_t* src = local_bins[axis].data();
                for (int32_t b = 0; b < BIN_COUNT; ++b) {
                    dst[b] += src[b];
                }
            }
        }
    }

    int64_t remaining = static_cast<int64_t>(data.size());
    const auto limit = static_cast<int64_t>(std::ceil(static_cast<double>(data.size()) * static_cast<double>(1.0f - ratio)));
    while (remaining > limit) {
        uint64_t minimum = std::numeric_limits<uint64_t>::max();
        int32_t selected = -1;
        for (int32_t side = 0; side < 6; ++side) {
            const int32_t axis = side / 2;
            if (start[axis] >= end[axis]) {
                continue;
            }
            const uint64_t count = bins[axis][side % 2 ? end[axis] : start[axis]];
            if (count < minimum) {
                minimum = count;
                selected = side;
            }
        }
        if (selected < 0) {
            break;
        }
        if (selected % 2) {
            --end[selected / 2];
        } else {
            ++start[selected / 2];
        }
        remaining -= static_cast<int64_t>(minimum);
    }
    for (size_t axis = 0; axis < 3; ++axis) {
        result.max()[axis] = end[axis] / scale[axis] + result.min()[axis];
        result.min()[axis] += start[axis] / scale[axis];
    }
    return result;
}

std::vector<uint32_t> morton_order(const Splat& data) {
    std::vector<uint32_t> indices(data.size());
    if (indices.size() >= 65536) {
        utility::threading::parallel_chunks(indices.size(), Splat::PAGE_ROWS, [&](size_t begin, size_t end) {
            uint32_t* ptr = indices.data();
            for (size_t i = begin; i < end; ++i) {
                ptr[i] = static_cast<uint32_t>(i);
            }
        });
    } else {
        std::iota(indices.begin(), indices.end(), 0u);
    }
    if (indices.size() < 2) {
        return indices;
    }
    const auto cache = data.table().cache() ? data.table().cache() : storage::TieredCache::current();
    auto& pool = utility::threading::default_pool();

    const auto sort = [&](auto&& self, std::span<uint32_t> slice, bool is_full_sequential) -> void {
        if (slice.size() < 2) {
            return;
        }
        const auto box = is_full_sequential ? bounds(data) : bounds(data, slice);
        const auto& min = box.min();
        const auto& max = box.max();
        Eigen::Vector3f scale;
        for (size_t axis = 0; axis < 3; ++axis) {
            const float span = max[axis] - min[axis];
            if (!std::isfinite(span)) {
                return;
            }
            const float s = (span == 0.0f) ? 0.0f : (1024.0f / span);
            scale[axis] = std::isfinite(s) ? s : 0.0f;
        }
        if (scale[0] == 0.0f && scale[1] == 0.0f && scale[2] == 0.0f) {
            return;
        }

        std::vector<std::pair<size_t, size_t>> sub_ranges;
        auto collect_tie_ranges = [&](size_t count, auto&& key_at) {
            for (size_t start = 0; start < count;) {
                size_t end = start + 1;
                const uint32_t key = key_at(start);
                while (end < count && key_at(end) == key) {
                    ++end;
                }
                if (end - start > 256 && end - start < count) {
                    sub_ranges.emplace_back(start, end - start);
                }
                start = end;
            }
        };

        if (slice.size() <= 4096) {
            std::vector<MortonEntry> entries;
            entries.reserve(slice.size());
            {
                HotPointCursor cursor(data);
                for (uint32_t i : slice) {
                    const auto p = cursor.at(i);
                    entries.push_back(MortonEntry { encode_morton(p.x(), p.y(), p.z(), min, scale), i });
                }
            }
            std::ranges::stable_sort(entries, {}, &MortonEntry::code);
            for (size_t k = 0; k < entries.size(); ++k) {
                slice[k] = entries[k].idx;
            }
            collect_tie_ranges(entries.size(), [&](size_t k) { return entries[k].code; });
        } else {
            // Stable 3-pass 10-bit LSD radix sort (30-bit Morton keys): O(N), bit-identical to
            // stable_sort, frees all temporary buffers BEFORE recursing into sub-buckets.
            const size_t n = slice.size();
            size_t chunks = 1;
            if (n >= 65536 && pool.thread_count() > 1) {
                chunks = std::clamp<size_t>(
                    pool.thread_count(), size_t { 1 }, std::min<size_t>(size_t { 32 }, n / 16384)
                );
                if (pool.owns_current_thread()) {
                    chunks = std::min<size_t>(size_t { 8 }, chunks);
                }
            }

            storage::ScopedReservation entries_res;
            const uint64_t entries_bytes = static_cast<uint64_t>(n) * sizeof(MortonEntry);
            if (cache && entries_bytes >= (uint64_t { 1 } << 20)) {
                entries_res = cache->budget().reserve_compute(entries_bytes);
            }
            auto entries = std::make_unique_for_overwrite<MortonEntry[]>(n);

            const auto& parts = data.table().layout().partitions;
            const uint64_t hot_page_bytes = !parts.empty() ? static_cast<uint64_t>(parts[0].page_byte_size) : 0ULL;

            if (is_full_sequential) {
                const size_t pages = data.page_count();
                size_t encode_workers = std::min(chunks, pages);
                if (encode_workers > 1 && cache) {
                    encode_workers = cache->budget().recommended_concurrency(
                        hot_page_bytes, static_cast<uint32_t>(encode_workers)
                    );
                }
                utility::threading::parallel_chunks(
                    pages,
                    1,
                    [&](size_t begin, size_t end) {
                        for (size_t page = begin; page < end; ++page) {
                            const auto chunk = data.pin_read_chunk(page, ColHot, storage::PinHint::Streaming);
                            const size_t start = chunk.start_row();
                            const size_t count = chunk.count();
                            const auto xs = chunk.x();
                            const auto ys = chunk.y();
                            const auto zs = chunk.z();
                            MortonEntry* dst = entries.get() + start;
                            for (size_t i = 0; i < count; ++i) {
                                dst[i] = MortonEntry {
                                    encode_morton(xs[i], ys[i], zs[i], min, scale),
                                    static_cast<uint32_t>(start + i)
                                };
                            }
                        }
                    },
                    encode_workers
                );
            } else {
                size_t encode_workers = chunks;
                if (encode_workers > 1 && cache) {
                    encode_workers = cache->budget().recommended_concurrency(
                        hot_page_bytes, static_cast<uint32_t>(encode_workers)
                    );
                }
                const size_t encode_grain = std::max<size_t>(1, (n + encode_workers - 1) / encode_workers);
                utility::threading::parallel_chunks(
                    n,
                    encode_grain,
                    [&](size_t begin, size_t end) {
                        HotPointCursor cursor(data);
                        MortonEntry* dst = entries.get();
                        for (size_t k = begin; k < end; ++k) {
                            const uint32_t idx = slice[k];
                            const auto p = cursor.at(idx);
                            dst[k] = MortonEntry { encode_morton(p.x(), p.y(), p.z(), min, scale), idx };
                        }
                    },
                    encode_workers
                );
            }

            // All ColHot leases are released before reserving radix scratch buffer.
            storage::ScopedReservation scratch_res;
            if (cache && entries_bytes >= (uint64_t { 1 } << 20)) {
                scratch_res = cache->budget().reserve_compute(entries_bytes);
            }
            auto scratch = std::make_unique_for_overwrite<MortonEntry[]>(n);

            const std::span<MortonEntry> sorted = utility::radix_sort<30>(
                std::span<MortonEntry>(entries.get(), n),
                std::span<MortonEntry>(scratch.get(), n),
                [](const MortonEntry& e) noexcept { return e.code; },
                chunks
            );

            const size_t copy_grain = std::max<size_t>(1, (n + chunks - 1) / chunks);
            utility::threading::parallel_chunks(
                n,
                copy_grain,
                [&](size_t begin, size_t end) {
                    const MortonEntry* src = sorted.data();
                    uint32_t* dst = slice.data();
                    for (size_t i = begin; i < end; ++i) {
                        dst[i] = src[i].idx;
                    }
                },
                chunks
            );

            collect_tie_ranges(n, [&](size_t k) { return sorted[k].code; });

            scratch.reset();
            entries.reset();
            scratch_res.release();
            entries_res.release();
        }

        for (const auto [start, length] : sub_ranges) {
            self(self, slice.subspan(start, length), false);
        }
    };

    sort(sort, indices, true);
    return indices;
}
} // namespace splat_transform::splat
