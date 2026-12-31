module;

#include <zlib-ng.h>
// The shared-pool API is provided for the statically linked, pinned zstd build.
#define ZSTD_STATIC_LINKING_ONLY
#include <zstd.h>

export module splat_transform.codec.compression;

import std;
import splat_transform.utility;
import splat_transform.storage;
import splat_transform.codec.quantization;

namespace splat_transform::codec {
// The producer fills an exact byte range. Parallel gzip jobs may call it
// concurrently, including the preceding 32 KiB used as a DEFLATE dictionary.
export using ReadRange = std::move_only_function<void(size_t, std::span<std::byte>) const>;
export using WriteChunk = std::move_only_function<void(std::span<const std::byte>) const>;

std::atomic<size_t> active_stream_encoders { 0 };

class ActiveEncoderGuard {
public:
    ActiveEncoderGuard() noexcept { active_stream_encoders.fetch_add(1, std::memory_order_relaxed); }
    ~ActiveEncoderGuard() noexcept { active_stream_encoders.fetch_sub(1, std::memory_order_relaxed); }
    ActiveEncoderGuard(const ActiveEncoderGuard&) = delete;
    ActiveEncoderGuard& operator=(const ActiveEncoderGuard&) = delete;
};

void append_u32_le(Bytes& output, uint32_t value) {
    if constexpr (std::endian::native != std::endian::little) {
        value = std::byteswap(value);
    }
    output.append_range(std::bit_cast<std::array<std::byte, sizeof(value)>>(value));
}

struct alignas(64) AlignedChunk {
    std::byte bytes[64];
};

struct DeflateArena {
    std::vector<AlignedChunk> slab;
    bool in_use = false;
};

extern "C" {
static void* zng_arena_alloc(void* opaque, unsigned int items, unsigned int size) noexcept {
    const size_t total = static_cast<size_t>(items) * static_cast<size_t>(size);
    if (total == 0) {
        return nullptr;
    }
    auto* arena = static_cast<DeflateArena*>(opaque);
    if (arena && !arena->in_use) {
        try {
            const size_t chunks = (total + sizeof(AlignedChunk) - 1) / sizeof(AlignedChunk);
            if (arena->slab.size() < chunks) {
                arena->slab.resize(chunks);
            }
            std::memset(arena->slab.data(), 0, total);
            arena->in_use = true;
            return arena->slab.data();
        } catch (...) {
            return nullptr;
        }
    }
    return std::calloc(items, size);
}

static void zng_arena_free(void* opaque, void* address) noexcept {
    if (!address) {
        return;
    }
    auto* arena = static_cast<DeflateArena*>(opaque);
    if (arena && arena->in_use && address == arena->slab.data()) {
        arena->in_use = false;
        return;
    }
    std::free(address);
}
}

void bind_deflate_arena(zng_stream& stream, DeflateArena& arena) noexcept {
    stream.zalloc = &zng_arena_alloc;
    stream.zfree = &zng_arena_free;
    stream.opaque = &arena;
}

class ZngStream {
public:
    explicit ZngStream(bool encode, int32_t level, int32_t window_bits = 31, DeflateArena* arena = nullptr)
        : encode_(encode) {
        if (arena) {
            bind_deflate_arena(this->stream_, *arena);
        }
        const int32_t status =
            encode ? zng_deflateInit2(&this->stream_, level, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY)
                   : zng_inflateInit2(&this->stream_, 47);
        if (status != Z_OK) {
            throw std::runtime_error("Cannot initialize gzip stream");
        }
    }
    ~ZngStream() {
        if (this->encode_) {
            zng_deflateEnd(&this->stream_);
        } else {
            zng_inflateEnd(&this->stream_);
        }
    }
    ZngStream(const ZngStream&) = delete;
    ZngStream& operator=(const ZngStream&) = delete;
    zng_stream& stream() noexcept { return this->stream_; }

private:
    zng_stream stream_ {};
    bool encode_;
};

int32_t compression_workers(size_t size, size_t job_size, size_t per_worker_bytes) {
    const size_t total = utility::threading::default_pool().thread_count();
    const size_t concurrent = std::max<size_t>(1, active_stream_encoders.load(std::memory_order_relaxed));
    size_t available = std::max<size_t>(1, total / concurrent);
    if (const auto cache = storage::TieredCache::current(); cache && !cache->budget().is_unlimited()) {
        const auto& budget = cache->budget();
        const uint64_t limit = budget.limit_bytes();
        const size_t budget_workers = std::max<size_t>(
            1, static_cast<size_t>(budget.recommended_concurrency(per_worker_bytes, static_cast<uint32_t>(available)))
        );
        const size_t constrained_cap =
            limit <= (512ULL << 20) ? size_t { 4 } : (limit <= (1ULL << 30) ? size_t { 8 } : available);
        available = std::min({ available, budget_workers, constrained_cap });
    }
    return static_cast<int32_t>(std::max<size_t>(1, std::min(available, size / job_size)));
}

struct GzipBlock {
    Bytes bytes;
    uint32_t checksum;
    size_t size;
};

GzipBlock compress_block(
    std::span<const std::byte> data, std::span<const std::byte> dictionary, int32_t level, bool last,
    DeflateArena* arena
) {
    ZngStream state(true, level, -15, arena);
    auto& stream = state.stream();
    if (!dictionary.empty() &&
        zng_deflateSetDictionary(
            &stream, reinterpret_cast<const uint8_t*>(dictionary.data()), static_cast<uint32_t>(dictionary.size())
        ) != Z_OK) {
        throw std::runtime_error("Cannot set gzip dictionary");
    }
    GzipBlock result {
        Bytes(static_cast<size_t>(zng_deflateBound(&stream, static_cast<unsigned long>(data.size()))) + 16),
        zng_crc32_z(0, reinterpret_cast<const uint8_t*>(data.data()), data.size()),
        data.size(),
    };
    stream.next_in = reinterpret_cast<const uint8_t*>(data.data());
    stream.avail_in = static_cast<uint32_t>(data.size());
    stream.next_out = reinterpret_cast<uint8_t*>(result.bytes.data());
    stream.avail_out = static_cast<uint32_t>(result.bytes.size());
    const int32_t status = zng_deflate(&stream, last ? Z_FINISH : Z_SYNC_FLUSH);
    if (status != (last ? Z_STREAM_END : Z_OK) || stream.avail_in || !stream.avail_out) {
        throw std::runtime_error("Cannot compress gzip block");
    }
    result.bytes.resize(static_cast<size_t>(stream.total_out));
    return result;
}

template<typename F>
concept GzipWindowProvider = requires(
    F& f, size_t slot, size_t offset, size_t count, size_t dict,
    GzipBlock (*consume)(std::span<const std::byte>, std::span<const std::byte>)
) {
    { f(slot, offset, count, dict, consume) } -> std::same_as<GzipBlock>;
};

template<
    GzipWindowProvider WithWindow,
    std::invocable<size_t, size_t> NextChunk,
    std::invocable<std::span<const std::byte>> WriteFn>
    requires std::convertible_to<std::invoke_result_t<NextChunk, size_t, size_t>, std::span<const std::byte>>
void gzip_impl(size_t size, WithWindow&& with_window, NextChunk&& next_chunk, WriteFn&& write, int32_t level) {
    ActiveEncoderGuard guard;
    constexpr size_t BLOCK_SIZE = 1024 * 1024;
    if (size >= 2 * BLOCK_SIZE) {
        // Byte-aligned raw DEFLATE blocks share the preceding 32 KiB dictionary.
        // Their concatenation is one gzip member, including one combined CRC32.
        constexpr size_t GZIP_PER_WORKER_BYTES = 4ULL << 20;
        const auto workers = compression_workers(size, BLOCK_SIZE, GZIP_PER_WORKER_BYTES);
        storage::ScopedReservation codec_reservation;
        if (const auto cache = storage::TieredCache::current(); cache && !cache->budget().is_unlimited()) {
            codec_reservation =
                cache->budget().reserve_compute(static_cast<uint64_t>(workers) * GZIP_PER_WORKER_BYTES);
        }
        const std::array<std::byte, 10> header {
            std::byte { 0x1f },
            std::byte { 0x8b },
            std::byte { 8 },
            std::byte {},
            std::byte {},
            std::byte {},
            std::byte {},
            std::byte {},
            static_cast<std::byte>(
                level == 9   ? 2
                : level == 1 ? 4
                             : 0
            ),
            std::byte { 255 },
        };
        write(header);
        uint32_t checksum = 0;
        if (workers <= 1) {
            DeflateArena arena;
            for (size_t offset = 0; offset < size;) {
                const size_t count = std::min(BLOCK_SIZE, size - offset);
                const size_t dictionary_size = std::min(offset, static_cast<size_t>(32768));
                const bool last = offset + count == size;
                auto block = with_window(
                    size_t { 0 }, offset, count, dictionary_size,
                    [&](std::span<const std::byte> block_data, std::span<const std::byte> dictionary) {
                        return compress_block(block_data, dictionary, level, last, &arena);
                    }
                );
                write(block.bytes);
                checksum = zng_crc32_combine(checksum, block.checksum, static_cast<z_off64_t>(block.size));
                offset += count;
            }
        } else {
            auto& pool = utility::threading::default_pool();
            std::vector<DeflateArena> arenas(static_cast<size_t>(workers));
            for (size_t offset = 0; offset < size;) {
                utility::threading::TaskGroup<GzipBlock> pending(pool, static_cast<size_t>(workers));
                for (int32_t i = 0; i < workers && offset < size; ++i) {
                    const size_t count = std::min(BLOCK_SIZE, size - offset);
                    const size_t dictionary_size = std::min(offset, static_cast<size_t>(32768));
                    const bool last = offset + count == size;
                    const size_t slot = static_cast<size_t>(i);
                    auto* arena = &arenas[slot];
                    pending.submit([&, slot, offset, count, dictionary_size, last, arena] {
                        return with_window(
                            slot, offset, count, dictionary_size,
                            [&](std::span<const std::byte> block_data, std::span<const std::byte> dictionary) {
                                return compress_block(block_data, dictionary, level, last, arena);
                            }
                        );
                    });
                    offset += count;
                }
                for (size_t i = 0; i < pending.size(); ++i) {
                    auto block = pending.get(i);
                    write(block.bytes);
                    checksum = zng_crc32_combine(checksum, block.checksum, static_cast<z_off64_t>(block.size));
                }
            }
        }
        Bytes trailer;
        trailer.reserve(8);
        append_u32_le(trailer, checksum);
        append_u32_le(trailer, static_cast<uint32_t>(size));
        write(trailer);
        return;
    }
    constexpr size_t CHUNK_SIZE = 128 * 1024;
    ZngStream state(true, level);
    auto& stream = state.stream();
    std::array<std::byte, CHUNK_SIZE> output;
    size_t offset = 0;
    for (;;) {
        if (!stream.avail_in && offset < size) {
            const size_t count = std::min(CHUNK_SIZE, size - offset);
            const std::span<const std::byte> input = next_chunk(offset, count);
            stream.next_in = reinterpret_cast<const uint8_t*>(input.data());
            stream.avail_in = static_cast<uint32_t>(input.size());
            offset += input.size();
        }
        stream.next_out = reinterpret_cast<uint8_t*>(output.data());
        stream.avail_out = static_cast<uint32_t>(output.size());
        const int32_t status = zng_deflate(&stream, offset == size ? Z_FINISH : Z_NO_FLUSH);
        write(std::span(output).first(output.size() - stream.avail_out));
        if (status == Z_STREAM_END) {
            return;
        }
        if (status != Z_OK) {
            throw std::runtime_error(stream.msg ? stream.msg : "Cannot compress gzip stream");
        }
    }
}

ZSTD_threadPool* zstd_pool() {
    // zstd exposes its own shared-pool type, not a user-supplied task executor.
    // Share one bounded pool across contexts instead of creating one per file.
    static const auto pool = std::unique_ptr<ZSTD_threadPool, decltype(&ZSTD_freeThreadPool)>(
        ZSTD_createThreadPool(utility::threading::default_thread_count()), ZSTD_freeThreadPool
    );
    if (!pool) {
        throw std::bad_alloc();
    }
    return pool.get();
}

size_t check_zstd(size_t status) {
    if (ZSTD_isError(status)) {
        throw std::runtime_error(ZSTD_getErrorName(status));
    }
    return status;
}

struct ZstdPlan {
    bool multithreaded = false;
    size_t job_size = 1024 * 1024;
    int32_t workers = 1;
    uint64_t working_bytes = 0;
};

ZstdPlan plan_zstd(size_t size) {
    ZstdPlan plan;
    plan.job_size = size < 8 * 1024 * 1024 ? 1024 * 1024 : 4 * 1024 * 1024;
    // Keep Zstd MT framing purely a function of input size so output bytes are
    // deterministic regardless of cpuWorkers, MemoryBudget, or concurrent WriteTask load.
    if (size >= 2 * plan.job_size) {
        const size_t per_worker_bytes = plan.job_size * 3;
        plan.multithreaded = true;
        plan.workers = std::max<int32_t>(1, compression_workers(size, plan.job_size, per_worker_bytes));
        plan.working_bytes = static_cast<uint64_t>(plan.workers) * per_worker_bytes;
    } else {
        plan.working_bytes = std::min<uint64_t>(size, 2ULL << 20);
    }
    return plan;
}

auto zstd_context(const ZstdPlan& plan, int32_t level) {
    auto context = std::unique_ptr<ZSTD_CCtx, decltype(&ZSTD_freeCCtx)>(ZSTD_createCCtx(), ZSTD_freeCCtx);
    if (!context) {
        throw std::bad_alloc();
    }
    auto parameter = [&](ZSTD_cParameter key, int32_t value) {
        check_zstd(ZSTD_CCtx_setParameter(context.get(), key, value));
    };
    parameter(ZSTD_c_compressionLevel, level);
    if (plan.multithreaded) {
        check_zstd(ZSTD_CCtx_refThreadPool(context.get(), zstd_pool()));
        parameter(ZSTD_c_nbWorkers, plan.workers);
        parameter(ZSTD_c_jobSize, static_cast<int32_t>(plan.job_size));
    }
    return context;
}

export Bytes gzip(std::span<const std::byte> data, int32_t level = 6) {
    Bytes output;
    gzip_impl(
        data.size(),
        [&](size_t, size_t offset, size_t count, size_t dictionary_size, auto&& consume) {
            return consume(data.subspan(offset, count), data.subspan(offset - dictionary_size, dictionary_size));
        },
        [&](size_t offset, size_t count) { return data.subspan(offset, count); },
        [&](std::span<const std::byte> chunk) { output.append_range(chunk); }, level
    );
    return output;
}

export Bytes gunzip(std::span<const std::byte> data) {
    if (data.empty()) {
        throw std::runtime_error("Invalid or truncated gzip stream");
    }
    ZngStream state(false, 0);
    auto& stream = state.stream();
    Bytes output;
    std::array<std::byte, 131072> chunk;
    size_t offset = 0;
    for (;;) {
        if (!stream.avail_in && offset < data.size()) {
            const auto count =
                std::min(data.size() - offset, static_cast<size_t>(std::numeric_limits<uint32_t>::max()));
            stream.next_in = reinterpret_cast<const uint8_t*>(data.data() + offset);
            stream.avail_in = static_cast<uint32_t>(count);
            offset += count;
        }
        stream.next_out = reinterpret_cast<uint8_t*>(chunk.data());
        stream.avail_out = static_cast<uint32_t>(chunk.size());
        const int32_t status = zng_inflate(&stream, Z_NO_FLUSH);
        output.append_range(std::span(chunk).first(chunk.size() - stream.avail_out));
        if (status == Z_STREAM_END) {
            if (stream.avail_in == 0 && offset == data.size()) {
                break;
            }
            if (zng_inflateReset(&stream) != Z_OK) {
                throw std::runtime_error(stream.msg ? stream.msg : "Cannot reset gzip stream");
            }
            continue;
        }
        if (status != Z_OK || (stream.avail_out == chunk.size() && !stream.avail_in && offset == data.size())) {
            throw std::runtime_error(stream.msg ? stream.msg : "Invalid or truncated gzip stream");
        }
    }
    return output;
}

export Bytes zstd_compress(std::span<const std::byte> data, int32_t level = 7) {
    ActiveEncoderGuard guard;
    const auto plan = plan_zstd(data.size());
    storage::ScopedReservation codec_reservation;
    if (const auto cache = storage::TieredCache::current(); cache && !cache->budget().is_unlimited()) {
        codec_reservation = cache->budget().reserve_compute(plan.working_bytes);
    }
    auto context = zstd_context(plan, level);
    Bytes result(ZSTD_compressBound(data.size()));
    result.resize(check_zstd(ZSTD_compress2(context.get(), result.data(), result.size(), data.data(), data.size())));
    return result;
}

export Bytes zstd_decompress(std::span<const std::byte> data) {
    auto stream = std::unique_ptr<ZSTD_DStream, decltype(&ZSTD_freeDStream)>(ZSTD_createDStream(), ZSTD_freeDStream);
    if (!stream) {
        throw std::bad_alloc();
    }
    check_zstd(ZSTD_initDStream(stream.get()));
    Bytes result;
    Bytes chunk(ZSTD_DStreamOutSize());
    ZSTD_inBuffer input { data.data(), data.size(), 0 };
    size_t status = 0;
    do {
        ZSTD_outBuffer output { chunk.data(), chunk.size(), 0 };
        const auto previous = input.pos;
        status = check_zstd(ZSTD_decompressStream(stream.get(), &output, &input));
        result.append_range(std::span(chunk).first(output.pos));
        if (status && input.pos == previous && !output.pos) {
            throw std::runtime_error("Truncated zstd stream");
        }
    } while (input.pos < input.size || status);
    return result;
}

export void gzip_stream(size_t size, const ReadRange& read, const WriteChunk& write, int32_t level) {
    Bytes single_input;
    std::vector<Bytes> worker_buffers(std::max<size_t>(1, utility::threading::default_pool().thread_count()));
    gzip_impl(
        size,
        [&](size_t slot, size_t offset, size_t count, size_t dictionary_size, auto&& consume) {
            auto& input = worker_buffers[slot];
            input.resize(dictionary_size + count);
            read(offset - dictionary_size, input);
            return consume(std::span(input).subspan(dictionary_size), std::span(input).first(dictionary_size));
        },
        [&](size_t offset, size_t count) -> std::span<const std::byte> {
            if (single_input.size() < count) {
                single_input.resize(count);
            }
            auto slice = std::span(single_input).first(count);
            read(offset, slice);
            return slice;
        },
        write, level
    );
}

export void zstd_stream(size_t size, const ReadRange& read, const WriteChunk& write, int32_t level) {
    ActiveEncoderGuard guard;
    const auto plan = plan_zstd(size);
    const auto cache = storage::TieredCache::current();
    const bool constrained = cache && !cache->budget().is_unlimited();
    const size_t max_input_bytes = constrained ? static_cast<size_t>(2ULL << 20) : static_cast<size_t>(8ULL << 20);
    const size_t input_bytes = std::min(size, max_input_bytes);
    const size_t output_bytes = ZSTD_CStreamOutSize();
    storage::ScopedReservation codec_reservation;
    if (constrained) {
        codec_reservation = cache->budget().reserve_compute(plan.working_bytes + input_bytes + output_bytes);
    }
    auto context = zstd_context(plan, level);
    check_zstd(ZSTD_CCtx_setPledgedSrcSize(context.get(), size));
    Bytes input(input_bytes);
    Bytes output(output_bytes);
    size_t offset = 0;
    do {
        const size_t count = std::min(input.size(), size - offset);
        read(offset, std::span(input).first(count));
        offset += count;
        ZSTD_inBuffer in { input.data(), count, 0 };
        const auto directive = offset == size ? ZSTD_e_end : ZSTD_e_continue;
        size_t remaining;
        do {
            ZSTD_outBuffer out { output.data(), output.size(), 0 };
            remaining = check_zstd(ZSTD_compressStream2(context.get(), &out, &in, directive));
            write(std::span(output).first(out.pos));
        } while (in.pos < in.size || (directive == ZSTD_e_end && remaining));
    } while (offset < size);
}
} // namespace splat_transform::codec
