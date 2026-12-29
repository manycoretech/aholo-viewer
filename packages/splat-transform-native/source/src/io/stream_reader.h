#pragma once
#include <io/file.h>
#include <utility/thread_pool.h>
#include <storage/tiered_cache.h>
#include <algorithm>
#include <array>
#include <bit>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <limits>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace splat_transform::io {
template<typename T>
    requires std::is_trivially_copyable_v<T>
inline void encode_scalar(std::byte* target, T value, bool little_endian = true) noexcept {
    auto bytes = std::bit_cast<std::array<std::byte, sizeof(T)>>(value);
    if (little_endian != (std::endian::native == std::endian::little)) {
        std::ranges::reverse(bytes);
    }
    std::copy_n(bytes.begin(), sizeof(T), target);
}

inline size_t splat_chunk_bytes(uint32_t column_mask, size_t sh_count) noexcept {
    size_t row_bytes = 0;
    if (column_mask & splat::ColHot) {
        row_bytes += 16;
    }
    if (column_mask & splat::ColShape) {
        row_bytes += 28;
    }
    if (column_mask & splat::ColColor) {
        row_bytes += 12;
    }
    if ((column_mask & splat::ColSH) && sh_count > 0) {
        row_bytes += sh_count * sizeof(float);
    }
    return row_bytes * splat::Splat::PAGE_ROWS;
}

inline size_t io_worker_count(size_t pages, size_t bytes_per_page) {
    if (pages <= 1) {
        return 1;
    }
    const auto max_workers = static_cast<uint32_t>(
        std::min<size_t>(utility::threading::default_pool().thread_count(), pages)
    );
    if (max_workers <= 1) {
        return 1;
    }
    if (bytes_per_page > 0) {
        if (auto cache = storage::TieredCache::current()) {
            return std::max<uint32_t>(1u, cache->budget().recommended_concurrency(bytes_per_page, max_workers));
        }
    }
    return max_workers;
}

inline uint64_t splat_pin_bytes(const splat::Splat& data, uint32_t mask) noexcept {
    const size_t pages = data.page_count();
    if (pages == 0) {
        return 0;
    }
    const auto& table = data.table();
    const auto& partitions = table.layout().partitions;
    uint64_t total = 0;
    for (size_t p_idx = 0; p_idx < partitions.size(); ++p_idx) {
        const auto& part = partitions[p_idx];
        if ((mask & (1u << part.partition_group)) == 0) {
            continue;
        }
        if (part.partition_group == 3 && data.sh_degree == 0) {
            continue;
        }
        const uint32_t tail_cap = table.page_capacity_rows(p_idx, pages - 1);
        const size_t tail_bytes = tail_cap > 0 ? part.frame_byte_size(tail_cap) : part.page_byte_size;
        total += static_cast<uint64_t>(pages - 1) * static_cast<uint64_t>(part.page_byte_size) +
                 static_cast<uint64_t>(tail_bytes);
    }
    return total;
}

struct PinnedChunks {
    storage::ScopedPrepinClaim claim;
    std::vector<splat::SplatChunkReadView> views;

    bool empty() const noexcept { return this->views.empty(); }
    size_t size() const noexcept { return this->views.size(); }
    const splat::SplatChunkReadView* data() const noexcept { return this->views.data(); }
    const splat::SplatChunkReadView* begin() const noexcept { return this->views.data(); }
    const splat::SplatChunkReadView* end() const noexcept { return this->views.data() + this->views.size(); }
    const splat::SplatChunkReadView& operator[](size_t index) const noexcept { return this->views[index]; }

    void clear() noexcept {
        this->views.clear();
        this->claim.release();
    }
};

namespace detail {
struct PrepinHandoffSlot {
    const splat::Splat* data = nullptr;
    uint32_t mask = 0;
    storage::ScopedPrepinClaim claim;
};

inline PrepinHandoffSlot& thread_prepin_handoff() noexcept {
    thread_local PrepinHandoffSlot slot;
    return slot;
}
} // namespace detail

class ScopedPrepinHandoff {
public:
    ScopedPrepinHandoff(const splat::Splat& data, uint32_t mask, storage::ScopedPrepinClaim&& claim) noexcept
        : prev_(std::exchange(detail::thread_prepin_handoff(), detail::PrepinHandoffSlot { &data, mask, std::move(claim) })) {}

    ScopedPrepinHandoff(const ScopedPrepinHandoff&) = delete;
    ScopedPrepinHandoff& operator=(const ScopedPrepinHandoff&) = delete;

    ~ScopedPrepinHandoff() noexcept { detail::thread_prepin_handoff() = std::move(this->prev_); }

private:
    detail::PrepinHandoffSlot prev_;
};

struct RowOrder {
    std::span<const uint32_t> indices;
    size_t count = 0;

    RowOrder() = default;
    RowOrder(const splat::Splat& data, std::span<const uint32_t> perm) noexcept
        : indices(perm), count(perm.empty() ? data.size() : perm.size()) {}

    bool identity() const noexcept { return this->indices.empty(); }
    bool empty() const noexcept { return this->count == 0; }
    size_t size() const noexcept { return this->count; }
    size_t operator[](size_t i) const noexcept {
        return this->indices.empty() ? i : static_cast<size_t>(this->indices[i]);
    }
};

// Spans are borrowed until the next read. Callers must join parallel decoding
// before advancing the reader. Compressed readers retain only a bounded window.
class StreamReader {
public:
    using Read = std::function<size_t(std::span<std::byte>)>;
    explicit StreamReader(const std::filesystem::path& path, size_t buffer_size = 1024 * 1024);
    explicit StreamReader(std::span<const std::byte> bytes, size_t buffer_size = 1024 * 1024);
    explicit StreamReader(Read read, size_t buffer_size = 1024 * 1024);
    size_t remaining() const { return this->remaining_; }
    std::span<const std::byte> peek(size_t count);
    std::span<const std::byte> take(size_t count);
    std::span<const std::byte> read_some(size_t maximum);
    void skip(size_t count);
    void require_end();
    void trim_buffer() noexcept;
    template<typename T>
        requires std::is_trivially_copyable_v<T>
    T read(bool little = true) { return decode_scalar<T>(this->take(sizeof(T)).data(), little); }

private:
    void fill(size_t minimum);
    Read read_;
    Bytes buffer_;
    size_t buffer_size_, remaining_ = std::numeric_limits<size_t>::max(), begin_ = 0, end_ = 0;
};

StreamReader gzip_reader(StreamReader& source);
StreamReader zstd_reader(StreamReader& source, size_t compressed_size = std::numeric_limits<size_t>::max());

// Partition parallel work on Splat::PAGE_ROWS boundaries so concurrent writers
// never contend on the same page.
template<std::invocable<size_t, size_t> F>
void parallel_rows(size_t rows, F&& run, size_t bytes_per_page = 0, size_t max_workers_override = 0) {
    if (rows <= splat::Splat::PAGE_ROWS) {
        run(0, rows);
        return;
    }
    const size_t pages = (rows + splat::Splat::PAGE_ROWS - 1) / splat::Splat::PAGE_ROWS;
    size_t workers = io_worker_count(pages, bytes_per_page);
    if (max_workers_override > 0) {
        workers = std::min(workers, max_workers_override);
    }
    if (workers <= 1) {
        run(0, rows);
        return;
    }
    auto& pool = utility::threading::default_pool();
    const size_t pages_per_worker = (pages + workers - 1) / workers;
    const size_t step = pages_per_worker * splat::Splat::PAGE_ROWS;
    utility::threading::TaskGroup<void> pending(pool, workers);
    for (size_t begin = 0; begin < rows; begin += step) {
        pending.submit(run, begin, std::min(rows, begin + step));
    }
    for (size_t i = 0; i < pending.size(); ++i) {
        pending.get(i);
    }
}

inline Eigen::AlignedBox3f row_bounds(
    const splat::Splat& data, std::span<const splat::SplatChunkReadView> pinned_chunks, const RowOrder& order
) {
    if (order.identity()) {
        return splat::bounds(data);
    }
    if (pinned_chunks.empty()) {
        return splat::bounds(data, order.indices);
    }
    Eigen::AlignedBox3f result(Eigen::Vector3f::Zero(), Eigen::Vector3f::Zero());
    if (order.empty()) {
        return result;
    }
    struct SliceBounds {
        float min_x = std::numeric_limits<float>::infinity();
        float min_y = std::numeric_limits<float>::infinity();
        float min_z = std::numeric_limits<float>::infinity();
        float max_x = -std::numeric_limits<float>::infinity();
        float max_y = -std::numeric_limits<float>::infinity();
        float max_z = -std::numeric_limits<float>::infinity();
    };
    const auto* chunks = pinned_chunks.data();
    const auto scan_slice = [&](size_t begin, size_t end) -> SliceBounds {
        SliceBounds sb;
        for (size_t i = begin; i < end; ++i) {
            const size_t idx = static_cast<size_t>(order.indices[i]);
            const auto& chunk = chunks[idx >> splat::Splat::PAGE_SHIFT];
            const size_t local = idx & splat::Splat::PAGE_MASK;
            const float vx = chunk.x()[local];
            const float vy = chunk.y()[local];
            const float vz = chunk.z()[local];
            if (vx < sb.min_x) {
                sb.min_x = vx;
            }
            if (vx > sb.max_x) {
                sb.max_x = vx;
            }
            if (vy < sb.min_y) {
                sb.min_y = vy;
            }
            if (vy > sb.max_y) {
                sb.max_y = vy;
            }
            if (vz < sb.min_z) {
                sb.min_z = vz;
            }
            if (vz > sb.max_z) {
                sb.max_z = vz;
            }
        }
        return sb;
    };
    SliceBounds total;
    if (order.size() > splat::Splat::PAGE_ROWS) {
        const size_t pages = (order.size() + splat::Splat::PAGE_ROWS - 1) / splat::Splat::PAGE_ROWS;
        std::vector<SliceBounds> partials(pages);
        parallel_rows(order.size(), [&](size_t begin, size_t end) {
            partials[begin >> splat::Splat::PAGE_SHIFT] = scan_slice(begin, end);
        });
        for (const auto& sb : partials) {
            if (sb.min_x < total.min_x) {
                total.min_x = sb.min_x;
            }
            if (sb.max_x > total.max_x) {
                total.max_x = sb.max_x;
            }
            if (sb.min_y < total.min_y) {
                total.min_y = sb.min_y;
            }
            if (sb.max_y > total.max_y) {
                total.max_y = sb.max_y;
            }
            if (sb.min_z < total.min_z) {
                total.min_z = sb.min_z;
            }
            if (sb.max_z > total.max_z) {
                total.max_z = sb.max_z;
            }
        }
    } else {
        total = scan_slice(0, order.size());
    }
    result.min() = Eigen::Vector3f(total.min_x, total.min_y, total.min_z);
    result.max() = Eigen::Vector3f(total.max_x, total.max_y, total.max_z);
    return result;
}

template<std::invocable<size_t, size_t> F>
void parallel_subrange(size_t count, size_t min_per_worker, size_t max_workers, F&& run_slice) {
    if (count < min_per_worker * 2 || max_workers <= 1) {
        run_slice(0, count);
        return;
    }
    auto& pool = utility::threading::default_pool();
    const size_t workers = std::min({ pool.thread_count(), max_workers, count / min_per_worker });
    if (workers <= 1) {
        run_slice(0, count);
        return;
    }
    const size_t step = (count + workers - 1) / workers;
    utility::threading::TaskGroup<void> pending(pool, workers);
    for (size_t b = 0; b < count; b += step) {
        pending.submit(run_slice, b, std::min(count, b + step));
    }
    for (size_t i = 0; i < pending.size(); ++i) {
        pending.get(i);
    }
}

inline PinnedChunks prepin_if_l1(
    const splat::Splat& data, uint32_t mask, uint64_t extra_working_bytes = 64ULL << 20
) {
    PinnedChunks pinned;
    if (data.empty()) {
        return pinned;
    }
    auto& handoff = detail::thread_prepin_handoff();
    if (handoff.data == &data && handoff.claim && (mask & ~handoff.mask) == 0) {
        pinned.claim = std::move(handoff.claim);
        handoff.data = nullptr;
        handoff.mask = 0;
    } else {
        const auto cache = data.table().cache() ? data.table().cache() : storage::TieredCache::current();
        if (cache) {
            pinned.claim = cache->try_claim_prepin(splat_pin_bytes(data, mask), extra_working_bytes);
            if (!pinned.claim) {
                return pinned;
            }
        }
    }
    const size_t pages = data.page_count();
    if (pages == 1) {
        pinned.views.reserve(1);
        pinned.views.push_back(data.pin_read_chunk(0, mask, storage::PinHint::Normal));
    } else {
        pinned.views.resize(pages);
        parallel_subrange(pages, 1, std::min<size_t>(pages, 8), [&](size_t b, size_t e) {
            for (size_t page = b; page < e; ++page) {
                pinned.views[page] = data.pin_read_chunk(page, mask, storage::PinHint::Normal);
            }
        });
    }
    return pinned;
}

template<std::invocable<size_t, const splat::SplatChunkReadView&, size_t> F>
void for_each_indexed_range(
    const splat::Splat& data,
    std::span<const splat::SplatChunkReadView> pinned_chunks,
    const RowOrder& order,
    size_t first,
    size_t count,
    uint32_t mask,
    bool parallel,
    F&& fn
) {
    if (count == 0) {
        return;
    }
    if (!pinned_chunks.empty()) {
        const auto* chunks = pinned_chunks.data();
        const auto run = [&](size_t b, size_t e) {
            for (size_t i = b; i < e; ++i) {
                const size_t idx = order[first + i];
                fn(first + i, chunks[idx >> splat::Splat::PAGE_SHIFT], idx & splat::Splat::PAGE_MASK);
            }
        };
        if (parallel) {
            parallel_subrange(count, 4096, utility::threading::default_pool().thread_count(), run);
        } else {
            run(0, count);
        }
        return;
    }

    if (order.identity()) {
        const size_t first_page = first >> splat::Splat::PAGE_SHIFT;
        const size_t last_page = (first + count - 1) >> splat::Splat::PAGE_SHIFT;
        if (first_page == last_page) {
            const auto chunk = data.pin_read_chunk(first_page, mask, storage::PinHint::Streaming);
            const auto run = [&](size_t b, size_t e) {
                for (size_t i = b; i < e; ++i) {
                    fn(first + i, chunk, (first + i) & splat::Splat::PAGE_MASK);
                }
            };
            if (parallel) {
                parallel_subrange(count, 4096, utility::threading::default_pool().thread_count(), run);
            } else {
                run(0, count);
            }
            return;
        }
        const auto run_pages = [&](size_t b, size_t e) {
            for (size_t row = first + b, end = first + e; row < end;) {
                const size_t page = row >> splat::Splat::PAGE_SHIFT;
                const size_t local_begin = row & splat::Splat::PAGE_MASK;
                const size_t n = std::min(splat::Splat::PAGE_ROWS - local_begin, end - row);
                const auto chunk = data.pin_read_chunk(page, mask, storage::PinHint::Streaming);
                for (size_t k = 0; k < n; ++k) {
                    fn(row + k, chunk, local_begin + k);
                }
                row += n;
            }
        };
        if (parallel) {
            const size_t page_bytes = splat_chunk_bytes(mask, (mask & splat::ColSH) ? data.sh_count() : 0);
            parallel_rows(count, run_pages, page_bytes);
        } else {
            run_pages(0, count);
        }
        return;
    }

    size_t cached_page = std::numeric_limits<size_t>::max();
    splat::SplatChunkReadView chunk;
    for (size_t i = 0; i < count; ++i) {
        const size_t idx = static_cast<size_t>(order.indices[first + i]);
        const size_t page = idx >> splat::Splat::PAGE_SHIFT;
        const size_t local = idx & splat::Splat::PAGE_MASK;
        if (page != cached_page) {
            chunk = {};
            chunk = data.pin_read_chunk(page, mask, storage::PinHint::Streaming);
            cached_page = page;
        }
        fn(first + i, chunk, local);
    }
}

template<std::invocable<size_t, const splat::SplatChunkReadView&, size_t> F>
void for_each_indexed_row(
    const splat::Splat& data,
    std::span<const splat::SplatChunkReadView> pinned_chunks,
    const RowOrder& order,
    uint32_t mask,
    bool parallel,
    F&& fn
) {
    for_each_indexed_range(data, pinned_chunks, order, 0, order.size(), mask, parallel, std::forward<F>(fn));
}
template<std::invocable<std::span<const std::byte>, size_t, size_t> F>
void decode_records(StreamReader& reader, size_t count, size_t stride, F&& decode, size_t bytes_per_page = 0) {
    if (!count || !stride) {
        return;
    }
    constexpr size_t MIN_BATCH_BYTES = static_cast<size_t>(8ULL << 20);
    constexpr size_t MAX_BATCH_BYTES = static_cast<size_t>(96ULL << 20);
    size_t max_batch_bytes = MAX_BATCH_BYTES;
    size_t min_batch_bytes = MIN_BATCH_BYTES;
    const auto cache = storage::TieredCache::current();
    const bool constrained = cache && !cache->budget().is_unlimited();
    if (constrained) {
        max_batch_bytes = std::clamp<size_t>(
            static_cast<size_t>(cache->budget().limit_bytes() / 32), static_cast<size_t>(4ULL << 20), MAX_BATCH_BYTES
        );
        min_batch_bytes = std::min(min_batch_bytes, max_batch_bytes);
    }
    const size_t page_stride_bytes =
        stride <= max_batch_bytes / splat::Splat::PAGE_ROWS ? splat::Splat::PAGE_ROWS * stride : max_batch_bytes;
    const size_t effective_page_bytes = bytes_per_page + page_stride_bytes;
    size_t batch_bytes = min_batch_bytes;
    const size_t total_pages = (count + splat::Splat::PAGE_ROWS - 1) / splat::Splat::PAGE_ROWS;
    const size_t workers = io_worker_count(total_pages, effective_page_bytes);
    if (workers > 1 && stride > 0) {
        const size_t pages_target = workers * 2;
        const size_t target_bytes = pages_target <= max_batch_bytes / std::max<size_t>(1, page_stride_bytes)
                                        ? pages_target * page_stride_bytes
                                        : max_batch_bytes;
        batch_bytes = std::clamp<size_t>(target_bytes, min_batch_bytes, max_batch_bytes);
    }
    size_t batch_rows = std::max(static_cast<size_t>(1), batch_bytes / stride);
    if (batch_rows >= splat::Splat::PAGE_ROWS) {
        batch_rows = (batch_rows / splat::Splat::PAGE_ROWS) * splat::Splat::PAGE_ROWS;
    } else if (stride <= 256 && (!constrained || splat::Splat::PAGE_ROWS * stride <= max_batch_bytes)) {
        batch_rows = splat::Splat::PAGE_ROWS;
    }
    storage::ScopedReservation io_reservation;
    if (constrained) {
        const size_t max_rows = std::min(batch_rows, count);
        io_reservation = cache->budget().reserve_compute(static_cast<uint64_t>(max_rows) * stride);
    }
    struct TrimGuard {
        StreamReader& stream;
        ~TrimGuard() noexcept { this->stream.trim_buffer(); }
    } trim_guard { reader };
    for (size_t first = 0; first < count;) {
        const size_t rows = std::min(batch_rows, count - first);
        const auto bytes = reader.take(rows * stride);
        const auto run = [&](size_t begin, size_t end) {
            decode(bytes.subspan(begin * stride, (end - begin) * stride), first + begin, end - begin);
        };
        if (batch_rows >= splat::Splat::PAGE_ROWS) {
            parallel_rows(rows, run, effective_page_bytes, workers);
        } else {
            run(0, rows);
        }
        first += rows;
    }
}
} // namespace splat_transform::io
