module;

#include <zlib-ng.h>
#include <zstd.h>

export module splat_transform.io.stream_reader;

import std;
import splat_transform.third_party.eigen;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.splat;
import splat_transform.io.core;

namespace splat_transform::io {
struct PrepinHandoffSlot {
    const splat::Splat* data = nullptr;
    uint32_t mask = 0;
    storage::ScopedPrepinClaim claim;
};

PrepinHandoffSlot& thread_prepin_handoff() noexcept {
    thread_local PrepinHandoffSlot slot;
    return slot;
}

export inline size_t splat_chunk_bytes(uint32_t column_mask, size_t sh_count) noexcept {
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

export inline size_t io_worker_count(size_t pages, size_t bytes_per_page) {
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

export inline uint64_t splat_pin_bytes(const splat::Splat& data, uint32_t mask) noexcept {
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

export struct PinnedChunks {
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

export class ScopedPrepinHandoff {
public:
    ScopedPrepinHandoff(const splat::Splat& data, uint32_t mask, storage::ScopedPrepinClaim&& claim) noexcept
        : prev_(std::exchange(thread_prepin_handoff(), PrepinHandoffSlot { &data, mask, std::move(claim) })) {}

    ScopedPrepinHandoff(const ScopedPrepinHandoff&) = delete;
    ScopedPrepinHandoff& operator=(const ScopedPrepinHandoff&) = delete;

    ~ScopedPrepinHandoff() noexcept { thread_prepin_handoff() = std::move(this->prev_); }

private:
    PrepinHandoffSlot prev_;
};

export struct RowOrder {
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
export class StreamReader {
public:
    using Read = std::move_only_function<size_t(std::span<std::byte>)>;

    explicit StreamReader(const std::filesystem::path& path, size_t buffer_size = 1024 * 1024)
        : buffer_size_(buffer_size) {
        FileStream stream(path, FileStream::Access::Read);
        this->remaining_ = stream.size();
        this->read_ = [stream = std::move(stream)](std::span<std::byte> target) mutable {
            return stream.read(target);
        };
    }

    explicit StreamReader(std::span<const std::byte> bytes, size_t buffer_size = 1024 * 1024)
        : read_([bytes](std::span<std::byte> target) mutable {
              const size_t count = std::min(bytes.size(), target.size());
              std::copy_n(bytes.begin(), count, target.begin());
              bytes = bytes.subspan(count);
              return count;
          }),
          buffer_size_(buffer_size), remaining_(bytes.size()) {}

    explicit StreamReader(Read read, size_t buffer_size = 1024 * 1024)
        : read_(std::move(read)), buffer_size_(buffer_size) {}

    size_t remaining() const noexcept { return this->remaining_; }

    std::span<const std::byte> peek(size_t count) {
        if (count > this->remaining_) {
            throw std::runtime_error("Truncated input stream");
        }
        this->fill(count);
        if (count > this->end_ - this->begin_) {
            throw std::runtime_error("Truncated input stream");
        }
        return std::span<const std::byte>(this->buffer_).subspan(this->begin_, count);
    }

    std::span<const std::byte> take(size_t count) {
        auto result = this->peek(count);
        this->begin_ += count;
        this->remaining_ -= count;
        return result;
    }

    std::span<const std::byte> read_some(size_t maximum) {
        if (!maximum || !this->remaining_) {
            return {};
        }
        this->fill(1);
        return this->take(std::min(maximum, this->end_ - this->begin_));
    }

    void skip(size_t count) {
        while (count) {
            const auto bytes = this->read_some(std::min(count, this->buffer_size_));
            if (bytes.empty()) {
                throw std::runtime_error("Truncated input stream");
            }
            count -= bytes.size();
        }
    }

    void require_end() {
        if (!this->read_some(1).empty()) {
            throw std::runtime_error("Unexpected trailing decoded data");
        }
    }

    void trim_buffer() noexcept {
        const size_t available = this->end_ - this->begin_;
        const size_t keep = std::max(available, this->buffer_size_);
        if (this->buffer_.capacity() <= keep) {
            return;
        }
        if (available == 0) {
            Bytes().swap(this->buffer_);
            this->begin_ = 0;
            this->end_ = 0;
            return;
        }
        try {
            Bytes shrunk(available);
            std::memcpy(shrunk.data(), this->buffer_.data() + this->begin_, available);
            this->buffer_.swap(shrunk);
            this->begin_ = 0;
            this->end_ = available;
        } catch (...) {
        }
    }

    template<typename T>
        requires std::is_trivially_copyable_v<T>
    T read(bool little = true) {
        return decode_scalar<T>(this->take(sizeof(T)).data(), little);
    }

private:
    void fill(size_t minimum) {
        if (minimum <= this->end_ - this->begin_) {
            return;
        }
        const size_t available = this->end_ - this->begin_;
        if (available) {
            std::memmove(this->buffer_.data(), this->buffer_.data() + this->begin_, available);
        }
        const size_t target_size = std::max(minimum, std::min(this->remaining_, this->buffer_size_));
        if (this->buffer_.capacity() > std::max(target_size, this->buffer_size_) * 2) {
            Bytes shrunk(target_size);
            if (available) {
                std::memcpy(shrunk.data(), this->buffer_.data(), available);
            }
            this->buffer_.swap(shrunk);
        } else {
            this->buffer_.resize(target_size);
        }
        this->begin_ = 0;
        this->end_ = available;
        while (this->end_ < minimum) {
            const size_t capacity = std::min(this->buffer_.size() - this->end_, this->remaining_ - this->end_);
            const size_t count = capacity ? this->read_(std::span(this->buffer_).subspan(this->end_, capacity)) : 0;
            this->end_ += count;
            if (!count) {
                this->remaining_ = this->end_;
                break;
            }
        }
    }

    Read read_;
    Bytes buffer_;
    size_t buffer_size_, remaining_ = std::numeric_limits<size_t>::max(), begin_ = 0, end_ = 0;
};

inline constexpr size_t COMPRESSED_CHUNK_BYTES = 1024 * 1024;
inline constexpr size_t ASYNC_GZIP_THRESHOLD_BYTES = 4 * 1024 * 1024;
inline constexpr size_t GZIP_BUFFER_BYTES = 8 * 1024 * 1024;

struct InflateHandle {
    InflateHandle() {
        if (zng_inflateInit2(&this->stream, 47) != Z_OK) {
            throw std::runtime_error("Cannot initialize gzip stream");
        }
    }
    ~InflateHandle() { zng_inflateEnd(&this->stream); }
    InflateHandle(const InflateHandle&) = delete;
    InflateHandle& operator=(const InflateHandle&) = delete;
    zng_stream stream {};
};

struct GzipState {
    explicit GzipState(StreamReader& input) : source_(input) {
        const size_t remaining = input.remaining();
        if (utility::threading::default_pool().thread_count() <= 1 || remaining < ASYNC_GZIP_THRESHOLD_BYTES ||
            remaining == std::numeric_limits<size_t>::max()) {
            return;
        }
        size_t num_slots = 8;
        size_t slot_bytes = 16ULL << 20;
        const auto cache = storage::TieredCache::current();
        const bool constrained = cache && !cache->budget().is_unlimited();
        if (constrained) {
            const uint64_t limit = cache->budget().limit_bytes();
            if (limit < (128ULL << 20)) {
                return;
            }
            if (limit < (1ULL << 30)) {
                num_slots = 4;
                slot_bytes = 2ULL << 20;
            } else if (limit < (2ULL << 30)) {
                num_slots = 4;
                slot_bytes = GZIP_BUFFER_BYTES;
            }
        }
        const uint64_t scaled_remaining = remaining > std::numeric_limits<uint64_t>::max() / 4
                                              ? std::numeric_limits<uint64_t>::max()
                                              : static_cast<uint64_t>(remaining) * 4;
        const uint64_t max_ring = std::max<uint64_t>(static_cast<uint64_t>(slot_bytes) * 2, scaled_remaining);
        num_slots = static_cast<size_t>(std::clamp<uint64_t>(max_ring / slot_bytes, 2, num_slots));
        if (constrained) {
            this->buffer_reservation_ =
                cache->budget().reserve_compute(static_cast<uint64_t>(num_slots) * static_cast<uint64_t>(slot_bytes));
        }
        this->slot_bytes_ = slot_bytes;
        this->slots_.resize(num_slots);
        for (auto& slot : this->slots_) {
            slot.data = std::make_unique_for_overwrite<std::byte[]>(slot_bytes);
        }
        this->async_ = true;
        this->producer_ = std::jthread([this](std::stop_token stop) { this->producer_loop(std::move(stop)); });
    }

    size_t read(std::span<std::byte> output) {
        return this->async_ ? this->read_async(output) : this->inflate_some(output);
    }

private:
    struct Slot {
        std::unique_ptr<std::byte[]> data;
        size_t len = 0;
    };

    size_t inflate_some(std::span<std::byte> output) {
        if (this->finished_) {
            return 0;
        }
        auto& stream = this->inflate_.stream;
        const size_t capacity = std::min(output.size(), static_cast<size_t>(std::numeric_limits<uint32_t>::max()));
        stream.next_out = reinterpret_cast<uint8_t*>(output.data());
        stream.avail_out = static_cast<uint32_t>(capacity);
        while (stream.avail_out) {
            if (!stream.avail_in && !this->input_ended_) {
                const auto input = this->source_.read_some(COMPRESSED_CHUNK_BYTES);
                if (input.empty()) {
                    this->input_ended_ = true;
                }
                stream.next_in = reinterpret_cast<const uint8_t*>(input.data());
                stream.avail_in = static_cast<uint32_t>(input.size());
            }
            const auto before = stream.avail_out;
            const auto status = zng_inflate(&stream, Z_NO_FLUSH);
            if (status == Z_STREAM_END) {
                if (!stream.avail_in && !this->input_ended_) {
                    const auto next = this->source_.read_some(COMPRESSED_CHUNK_BYTES);
                    if (next.empty()) {
                        this->input_ended_ = true;
                    }
                    stream.next_in = reinterpret_cast<const uint8_t*>(next.data());
                    stream.avail_in = static_cast<uint32_t>(next.size());
                }
                if (!stream.avail_in) {
                    this->finished_ = true;
                    break;
                }
                if (zng_inflateReset(&stream) != Z_OK) {
                    throw std::runtime_error(stream.msg ? stream.msg : "Cannot reset gzip stream");
                }
                continue;
            }
            if (status != Z_OK || (this->input_ended_ && before == stream.avail_out)) {
                throw std::runtime_error(stream.msg ? stream.msg : "Invalid gzip stream");
            }
        }
        return capacity - stream.avail_out;
    }

    void producer_loop(std::stop_token stop) {
        const size_t num_slots = this->slots_.size();
        size_t write_idx = 0;
        try {
            while (!stop.stop_requested()) {
                {
                    std::unique_lock lock(this->mutex_);
                    this->cv_.wait(lock, stop, [&] { return this->filled_ < num_slots; });
                    if (stop.stop_requested()) {
                        return;
                    }
                }
                const size_t got =
                    this->inflate_some(std::span<std::byte>(this->slots_[write_idx].data.get(), this->slot_bytes_));
                {
                    std::lock_guard lock(this->mutex_);
                    if (got > 0) {
                        this->slots_[write_idx].len = got;
                        write_idx = (write_idx + 1) % num_slots;
                        ++this->filled_;
                    }
                    if (got == 0 || this->finished_) {
                        this->producer_done_ = true;
                        this->cv_.notify_all();
                        return;
                    }
                }
                this->cv_.notify_one();
            }
        } catch (...) {
            std::lock_guard lock(this->mutex_);
            this->producer_error_ = std::current_exception();
            this->producer_done_ = true;
            this->cv_.notify_all();
        }
    }

    size_t read_async(std::span<std::byte> output) {
        const size_t num_slots = this->slots_.size();
        size_t copied = 0;
        while (copied < output.size()) {
            if (!this->has_active_slot_) {
                std::unique_lock lock(this->mutex_);
                this->cv_.wait(lock, [&] { return this->filled_ > 0 || this->producer_done_; });
                if (this->filled_ == 0) {
                    if (this->producer_error_) {
                        std::rethrow_exception(this->producer_error_);
                    }
                    break;
                }
                this->active_pos_ = 0;
                this->active_len_ = this->slots_[this->read_idx_].len;
                this->has_active_slot_ = true;
            }
            const size_t take = std::min(output.size() - copied, this->active_len_ - this->active_pos_);
            std::memcpy(
                output.data() + copied, this->slots_[this->read_idx_].data.get() + this->active_pos_, take
            );
            copied += take;
            this->active_pos_ += take;
            if (this->active_pos_ == this->active_len_) {
                this->has_active_slot_ = false;
                this->read_idx_ = (this->read_idx_ + 1) % num_slots;
                {
                    std::lock_guard lock(this->mutex_);
                    --this->filled_;
                }
                this->cv_.notify_one();
            }
        }
        return copied;
    }

    StreamReader& source_;
    InflateHandle inflate_;
    bool finished_ = false, input_ended_ = false, async_ = false;
    storage::ScopedReservation buffer_reservation_;
    size_t slot_bytes_ = 0;
    std::vector<Slot> slots_;
    size_t read_idx_ = 0, active_pos_ = 0, active_len_ = 0, filled_ = 0;
    bool has_active_slot_ = false;
    std::mutex mutex_;
    std::condition_variable_any cv_;
    bool producer_done_ = false;
    std::exception_ptr producer_error_;
    std::jthread producer_;
};

struct ZstdState {
    ZstdState(StreamReader& input, size_t length)
        : source(input), remaining(length), stream(ZSTD_createDStream(), ZSTD_freeDStream) {
        if (!this->stream || ZSTD_isError(ZSTD_initDStream(this->stream.get()))) {
            throw std::runtime_error("Cannot initialize Zstd stream");
        }
    }
    size_t read(std::span<std::byte> output) {
        ZSTD_outBuffer out { output.data(), output.size(), 0 };
        while (out.pos < out.size) {
            if (this->input.pos == this->input.size && !this->input_ended) {
                const auto bytes = this->source.read_some(std::min(this->remaining, COMPRESSED_CHUNK_BYTES));
                if (bytes.empty()) {
                    if (this->remaining != 0 && this->bounded) {
                        throw std::runtime_error("Truncated SPZ compressed stream");
                    }
                    this->input_ended = true;
                }
                this->remaining -= bytes.size();
                this->input = { bytes.data(), bytes.size(), 0 };
            }
            if (this->input_ended && this->finished_frame) {
                break;
            }
            const auto before = out.pos;
            const auto status = ZSTD_decompressStream(this->stream.get(), &out, &this->input);
            if (ZSTD_isError(status)) {
                throw std::runtime_error(ZSTD_getErrorName(status));
            }
            this->finished_frame = status == 0;
            if (this->input_ended && !this->finished_frame && out.pos == before) {
                throw std::runtime_error("Truncated Zstd stream");
            }
        }
        return out.pos;
    }
    StreamReader& source;
    size_t remaining;
    bool bounded = this->remaining != std::numeric_limits<size_t>::max();
    std::unique_ptr<ZSTD_DStream, decltype(&ZSTD_freeDStream)> stream;
    ZSTD_inBuffer input {};
    bool finished_frame = false, input_ended = false;
};

export StreamReader gzip_reader(StreamReader& source) {
    auto state = std::make_unique<GzipState>(source);
    return StreamReader([state = std::move(state)](std::span<std::byte> output) { return state->read(output); });
}

export StreamReader zstd_reader(StreamReader& source, size_t compressed_size = std::numeric_limits<size_t>::max()) {
    auto state = std::make_unique<ZstdState>(source, compressed_size);
    return StreamReader([state = std::move(state)](std::span<std::byte> output) { return state->read(output); });
}

// Partition parallel work on Splat::PAGE_ROWS boundaries so concurrent writers
// never contend on the same page.
export template<std::invocable<size_t, size_t> F>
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

export inline Eigen::AlignedBox3f row_bounds(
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

export template<std::invocable<size_t, size_t> F>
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

export inline PinnedChunks prepin_if_l1(
    const splat::Splat& data, uint32_t mask, uint64_t extra_working_bytes = 64ULL << 20
) {
    PinnedChunks pinned;
    if (data.empty()) {
        return pinned;
    }
    auto& handoff = thread_prepin_handoff();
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

export template<std::invocable<size_t, const splat::SplatChunkReadView&, size_t> F>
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

export template<std::invocable<size_t, const splat::SplatChunkReadView&, size_t> F>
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

export template<std::invocable<std::span<const std::byte>, size_t, size_t> F>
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
