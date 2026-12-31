export module splat_transform.splat.ops;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.splat.data;

namespace splat_transform::splat {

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

std::span<const float> scalar_column(const SplatChunkReadView& chunk, size_t attr) noexcept {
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
        return {};
    }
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
    size_t cached_page_ = std::numeric_limits<size_t>::max();
    SplatChunkReadView chunk_;
    std::span<const float> xs_;
    std::span<const float> ys_;
    std::span<const float> zs_;
};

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

// Borrow one scalar attribute without creating a column-oriented copy of a cloud.
export class AttributeView {
public:
    explicit AttributeView(std::span<const float> values, size_t stride = 1)
        : values_(values), size_(values.empty() ? 0 : 1 + (values.size() - 1) / stride), stride_(stride) {}
    AttributeView(const Splat& splat, size_t attribute)
        : splat_(&splat), attribute_(attribute) {}
    AttributeView(Splat&&, size_t) = delete;

    size_t size() const noexcept { return this->splat_ != nullptr ? this->splat_->size() : this->size_; }

    float operator[](size_t index) const {
        if (this->splat_ != nullptr) {
            return this->splat_->attribute(index, this->attribute_);
        }
        return this->values_[index * this->stride_];
    }

    void copy_range(
        size_t start_row,
        size_t count,
        std::span<float> out,
        storage::PinHint hint = storage::PinHint::Normal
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

private:
    std::span<const float> values_;
    const Splat* splat_ = nullptr;
    size_t size_ = 0;
    size_t attribute_ = 0;
    size_t stride_ = 1;
};

export Splat combine(std::vector<Splat>&& source, bool minimum_sh = false) {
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

    for (const auto& [i, part] : std::views::enumerate(source)) {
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
            active_sources.push_back(static_cast<size_t>(i));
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

    for (size_t part = dst_part_count; part-- > 0;) {
        const auto& dst_plan = output.table().layout().partitions[part];
        const bool is_sh_part = (part == 3);
        const size_t dst_sh = is_sh_part ? output.sh_count() : 0;

        auto fill_dst_page = [&](size_t dst_page) {
            const size_t dst_start = dst_page * Splat::PAGE_ROWS;
            const size_t dst_rows = output.page_row_count(dst_page);
            const size_t dst_end = dst_start + dst_rows;

            const auto it = std::ranges::upper_bound(cum_offsets, dst_start);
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

        const uint64_t per_worker_bytes =
            2ULL * static_cast<uint64_t>(std::max(1uz, dst_plan.page_byte_size));
        storage::parallel_pages(dst_pages, per_worker_bytes, fill_dst_page, active_cache);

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

export Eigen::AlignedBox3f bounds(const Splat& data) {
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
    const auto& parts = data.table().layout().partitions;
    const uint64_t hot_page_bytes = !parts.empty() ? static_cast<uint64_t>(parts[0].page_byte_size) : 0ULL;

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

    if (storage::bounded_page_workers(pages, hot_page_bytes, cache) <= 1) {
        for (size_t page = 0; page < pages; ++page) {
            merge_bounds(scan_page(page));
        }
    } else {
        std::vector<PageBounds> page_bounds(pages);
        storage::parallel_pages(
            pages, hot_page_bytes,
            [&](size_t page) { page_bounds[page] = scan_page(page); },
            cache
        );
        // Deterministic page-order reduction.
        for (const auto& pb : page_bounds) {
            merge_bounds(pb);
        }
    }

    result.min() = Eigen::Vector3f(total.min_x, total.min_y, total.min_z);
    result.max() = Eigen::Vector3f(total.max_x, total.max_y, total.max_z);
    return result;
}

export Eigen::AlignedBox3f bounds(const Splat& data, std::span<const uint32_t> indices) {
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

export Eigen::AlignedBox3f dense_bounds(const Splat& data, float ratio = 0.98f) {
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
        const float span = result.max()[static_cast<Eigen::Index>(axis)] - result.min()[static_cast<Eigen::Index>(axis)];
        if (!std::isfinite(span)) {
            return result;
        }
        bins[axis].resize(BIN_COUNT, 0);
        scale[static_cast<Eigen::Index>(axis)] = BIN_COUNT / std::max(span, 1e-9f);
    }

    auto accumulate_page = [&]<std::unsigned_integral BinT>(size_t page, std::array<std::vector<BinT>, 3>& target_bins) {
        const auto chunk = data.pin_read_chunk(page, ColHot, storage::PinHint::Streaming);
        const size_t n = chunk.count();
        const std::array<std::span<const float>, 3> axes { chunk.x(), chunk.y(), chunk.z() };
        for (size_t axis = 0; axis < 3; ++axis) {
            const float lo = result.min()[static_cast<Eigen::Index>(axis)];
            const float s = scale[static_cast<Eigen::Index>(axis)];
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
    constexpr uint64_t HIST_BYTES = 3ULL * static_cast<uint64_t>(BIN_COUNT) * sizeof(uint32_t);
    const auto& parts = data.table().layout().partitions;
    const uint64_t hot_page_bytes = !parts.empty() ? static_cast<uint64_t>(parts[0].page_byte_size) : 0ULL;
    const size_t workers = storage::bounded_page_workers(pages, hot_page_bytes + HIST_BYTES, cache);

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
        const auto idx = static_cast<Eigen::Index>(axis);
        result.max()[idx] = static_cast<float>(end[axis]) / scale[idx] + result.min()[idx];
        result.min()[idx] += static_cast<float>(start[axis]) / scale[idx];
    }
    return result;
}

export std::vector<uint32_t> morton_order(const Splat& data) {
    std::vector<uint32_t> indices(data.size());
    if (indices.size() >= 65536) {
        utility::threading::parallel_chunks(indices.size(), Splat::PAGE_ROWS, [&](size_t begin, size_t end) {
            uint32_t* ptr = indices.data();
            for (size_t i = begin; i < end; ++i) {
                ptr[i] = static_cast<uint32_t>(i);
            }
        });
    } else {
        std::ranges::iota(indices, 0u);
    }
    if (indices.size() < 2) {
        return indices;
    }
    const auto cache = data.table().cache() ? data.table().cache() : storage::TieredCache::current();
    auto& pool = utility::threading::default_pool();

    const auto sort = [&](this auto&& self, std::span<uint32_t> slice, bool is_full_sequential) -> void {
        if (slice.size() < 2) {
            return;
        }
        const auto box = is_full_sequential ? bounds(data) : bounds(data, slice);
        const auto& min = box.min();
        const auto& max = box.max();
        Eigen::Vector3f scale;
        for (Eigen::Index axis = 0; axis < 3; ++axis) {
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
                chunks = std::clamp(pool.thread_count(), 1uz, std::min(32uz, n / 16384));
                if (pool.owns_current_thread()) {
                    chunks = std::min(8uz, chunks);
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
                const size_t encode_grain = std::max(1uz, (n + encode_workers - 1) / encode_workers);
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

            const size_t copy_grain = std::max(1uz, (n + chunks - 1) / chunks);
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
            self(slice.subspan(start, length), false);
        }
    };

    sort(indices, true);
    return indices;
}

} // namespace splat_transform::splat
