#include "stream_reader.h"
#include "file_stream.h"
#include <zlib-ng.h>
#include <zstd.h>
#include <array>
#include <condition_variable>
#include <cstring>
#include <exception>
#include <memory>
#include <mutex>
#include <thread>

namespace splat_transform::io {
namespace {
constexpr size_t COMPRESSED_CHUNK_BYTES = 1024 * 1024;
constexpr size_t ASYNC_GZIP_THRESHOLD_BYTES = 4 * 1024 * 1024;
constexpr size_t GZIP_BUFFER_BYTES = 8 * 1024 * 1024;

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
} // namespace

StreamReader::StreamReader(Read read, size_t buffer_size) : read_(std::move(read)), buffer_size_(buffer_size) {}
StreamReader::StreamReader(const std::filesystem::path& path, size_t buffer_size) : buffer_size_(buffer_size) {
    auto stream = std::make_shared<FileStream>(path, FileStream::Access::Read);
    this->remaining_ = stream->size();
    this->read_ = [stream](std::span<std::byte> target) { return stream->read(target); };
}
StreamReader::StreamReader(std::span<const std::byte> bytes, size_t buffer_size)
    : read_([bytes](std::span<std::byte> target) mutable {
          const size_t count = std::min(bytes.size(), target.size());
          std::copy_n(bytes.begin(), count, target.begin());
          bytes = bytes.subspan(count);
          return count;
      }),
      buffer_size_(buffer_size), remaining_(bytes.size()) {}

void StreamReader::fill(size_t minimum) {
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
void StreamReader::trim_buffer() noexcept {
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
std::span<const std::byte> StreamReader::peek(size_t count) {
    if (count > this->remaining_) {
        throw std::runtime_error("Truncated input stream");
    }
    this->fill(count);
    if (count > this->end_ - this->begin_) {
        throw std::runtime_error("Truncated input stream");
    }
    return std::span<const std::byte>(this->buffer_).subspan(this->begin_, count);
}
std::span<const std::byte> StreamReader::take(size_t count) {
    auto result = this->peek(count);
    this->begin_ += count;
    this->remaining_ -= count;
    return result;
}
std::span<const std::byte> StreamReader::read_some(size_t maximum) {
    if (!maximum || !this->remaining_) {
        return {};
    }
    this->fill(1);
    return this->take(std::min(maximum, this->end_ - this->begin_));
}
void StreamReader::skip(size_t count) {
    while (count) {
        const auto bytes = this->read_some(std::min(count, this->buffer_size_));
        if (bytes.empty()) {
            throw std::runtime_error("Truncated input stream");
        }
        count -= bytes.size();
    }
}
void StreamReader::require_end() {
    if (!this->read_some(1).empty()) {
        throw std::runtime_error("Unexpected trailing decoded data");
    }
}
StreamReader gzip_reader(StreamReader& source) {
    auto state = std::make_shared<GzipState>(source);
    return StreamReader([state](std::span<std::byte> output) { return state->read(output); });
}
StreamReader zstd_reader(StreamReader& source, size_t compressed_size) {
    auto state = std::make_shared<ZstdState>(source, compressed_size);
    return StreamReader([state](std::span<std::byte> output) { return state->read(output); });
}
} // namespace splat_transform::io
