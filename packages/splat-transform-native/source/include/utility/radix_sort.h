#pragma once
#include <utility/thread_pool.h>
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

namespace splat_transform::utility {

constexpr uint32_t float_to_sortable_key(float val) noexcept {
    if (val == 0.0f) {
        val = 0.0f;
    }
    const uint32_t bits = std::bit_cast<uint32_t>(val);
    const uint32_t mask = (bits & 0x80000000u) ? 0xFFFFFFFFu : 0x80000000u;
    return bits ^ mask;
}

constexpr uint64_t double_to_sortable_key(double val) noexcept {
    if (val == 0.0) {
        val = 0.0;
    }
    const uint64_t bits = std::bit_cast<uint64_t>(val);
    const uint64_t mask = (bits & (uint64_t { 1 } << 63)) ? ~uint64_t { 0 } : (uint64_t { 1 } << 63);
    return bits ^ mask;
}

constexpr uint32_t int32_to_sortable_key(int32_t val) noexcept {
    return static_cast<uint32_t>(val) ^ 0x80000000u;
}

constexpr uint64_t int64_to_sortable_key(int64_t val) noexcept {
    return static_cast<uint64_t>(val) ^ (uint64_t { 1 } << 63);
}

template<typename K>
concept RadixKey = std::unsigned_integral<K> && (sizeof(K) == 4 || sizeof(K) == 8);

template<typename KeyFn, typename T>
concept RadixKeyExtractor =
    std::regular_invocable<KeyFn&, const T&> && RadixKey<std::remove_cvref_t<std::invoke_result_t<KeyFn&, const T&>>>;

namespace detail {

struct RadixPass {
    uint32_t shift = 0;
    uint32_t bits = 0;
    size_t mask = 0;
};

template<size_t TotalBits>
constexpr auto make_radix_passes() noexcept {
    constexpr size_t NumPasses = (TotalBits + 10) / 11;
    std::array<RadixPass, NumPasses> passes {};
    constexpr size_t base = TotalBits / NumPasses;
    constexpr size_t rem = TotalBits % NumPasses;
    uint32_t shift = 0;
    for (size_t i = 0; i < NumPasses; ++i) {
        const auto bits = static_cast<uint32_t>(base + (i < rem ? 1 : 0));
        passes[i] = RadixPass { shift, bits, (size_t { 1 } << bits) - 1 };
        shift += bits;
    }
    return passes;
}

inline size_t resolve_radix_chunks(size_t n, size_t chunks) noexcept {
    if (chunks > 0) {
        return std::min(chunks, std::max<size_t>(size_t { 1 }, n));
    }
    auto& pool = threading::default_pool();
    const size_t threads = pool.thread_count();
    if (n < 65536 || threads <= 1) {
        return 1;
    }
    size_t resolved = std::clamp<size_t>(threads, size_t { 1 }, std::min<size_t>(size_t { 32 }, n / 16384));
    if (pool.owns_current_thread()) {
        resolved = std::min<size_t>(size_t { 8 }, resolved);
    }
    return resolved;
}

template<std::invocable<size_t> Fn>
void run_radix_chunks(size_t chunks, Fn&& fn) {
    auto& pool = threading::default_pool();
    threading::TaskGroup<void> tasks(pool, chunks - 1);
    for (size_t c = 1; c < chunks; ++c) {
        tasks.submit(fn, c);
    }
    fn(size_t { 0 });
    for (size_t t = 0; t < tasks.size(); ++t) {
        tasks.get(t);
    }
}

} // namespace detail

// Parallel stable LSD radix sort over unsigned integer keys (uint32_t or uint64_t) using <=11-bit passes
// (30 -> 10+10+10; 32 -> 11+11+10; 64 -> 11+11+11+11+10+10; TotalBits==0 defaults to sizeof(Key)*8).
// Returns whichever of `buf_a` or `buf_b` holds the sorted output.
template<size_t TotalBits = 0, typename T, RadixKeyExtractor<T> KeyFn>
    requires std::is_trivially_copyable_v<T>
std::span<T> radix_sort(std::span<T> buf_a, std::span<T> buf_b, KeyFn&& key_of, size_t chunks = 0) {
    using Key = std::remove_cvref_t<std::invoke_result_t<KeyFn&, const T&>>;
    constexpr size_t Bits = TotalBits == 0 ? sizeof(Key) * 8 : TotalBits;
    static_assert(Bits > 0 && Bits <= sizeof(Key) * 8);

    const size_t n = buf_a.size();
    if (n <= 1) {
        return buf_a;
    }
    assert(buf_b.size() >= n);

    constexpr auto PASSES = detail::make_radix_passes<Bits>();
    constexpr size_t NUM_PASSES = PASSES.size();
    const size_t resolved_chunks = detail::resolve_radix_chunks(n, chunks);

    T* src = buf_a.data();
    T* dst = buf_b.data();

    if (resolved_chunks <= 1) {
        std::array<std::array<size_t, 2048>, NUM_PASSES> hists {};
        for (size_t i = 0; i < n; ++i) {
            const Key k = std::invoke(key_of, src[i]);
            for (size_t p = 0; p < NUM_PASSES; ++p) {
                ++hists[p][(k >> PASSES[p].shift) & static_cast<Key>(PASSES[p].mask)];
            }
        }
        for (size_t p = 0; p < NUM_PASSES; ++p) {
            auto& hist = hists[p];
            const size_t buckets = size_t { 1 } << PASSES[p].bits;
            size_t running = 0;
            bool constant_digit = false;
            for (size_t b = 0; b < buckets; ++b) {
                const size_t cnt = hist[b];
                if (cnt == n) {
                    constant_digit = true;
                    break;
                }
                hist[b] = running;
                running += cnt;
            }
            if (constant_digit) {
                continue;
            }
            const uint32_t shift = PASSES[p].shift;
            const Key mask = static_cast<Key>(PASSES[p].mask);
            for (size_t i = 0; i < n; ++i) {
                const T item = src[i];
                dst[hist[(std::invoke(key_of, item) >> shift) & mask]++] = item;
            }
            std::swap(src, dst);
        }
        return { src, n };
    }

    struct alignas(64) Hist2048 {
        std::array<size_t, 2048> buckets;
    };
    std::vector<Hist2048> hist(resolved_chunks);

    for (const auto& pass : PASSES) {
        const uint32_t shift = pass.shift;
        const size_t buckets = size_t { 1 } << pass.bits;
        const Key mask = static_cast<Key>(pass.mask);

        detail::run_radix_chunks(resolved_chunks, [&](size_t c) {
            const size_t begin = (n * c) / resolved_chunks;
            const size_t end = (n * (c + 1)) / resolved_chunks;
            size_t* local = hist[c].buckets.data();
            std::fill_n(local, buckets, size_t { 0 });
            for (size_t i = begin; i < end; ++i) {
                ++local[(std::invoke(key_of, src[i]) >> shift) & mask];
            }
        });

        size_t running = 0;
        bool single_bucket = false;
        for (size_t b = 0; b < buckets; ++b) {
            const size_t bucket_start = running;
            for (size_t c = 0; c < resolved_chunks; ++c) {
                const size_t cnt = hist[c].buckets[b];
                hist[c].buckets[b] = running;
                running += cnt;
            }
            if (running - bucket_start == n) {
                single_bucket = true;
                break;
            }
        }
        if (single_bucket) {
            continue;
        }

        detail::run_radix_chunks(resolved_chunks, [&](size_t c) {
            const size_t begin = (n * c) / resolved_chunks;
            const size_t end = (n * (c + 1)) / resolved_chunks;
            std::array<size_t, 2048> offsets;
            std::copy_n(hist[c].buckets.data(), buckets, offsets.data());
            for (size_t i = begin; i < end; ++i) {
                const T item = src[i];
                dst[offsets[(std::invoke(key_of, item) >> shift) & mask]++] = item;
            }
        });
        std::swap(src, dst);
    }

    return { src, n };
}

// Allocates `make_unique_for_overwrite<T[]>(data.size())`, runs `radix_sort<TotalBits>`, and copies back
// into `data` (in parallel when `chunks > 1`) if the final result landed in scratch.
template<size_t TotalBits = 0, typename T, RadixKeyExtractor<T> KeyFn>
    requires (std::is_trivially_copyable_v<T> && std::default_initializable<T>)
void radix_sort_inplace(std::span<T> data, KeyFn&& key_of, size_t chunks = 0) {
    const size_t n = data.size();
    if (n <= 1) {
        return;
    }
    const size_t resolved_chunks = detail::resolve_radix_chunks(n, chunks);
    auto scratch = std::make_unique_for_overwrite<T[]>(n);
    const std::span<T> result =
        radix_sort<TotalBits>(data, std::span<T>(scratch.get(), n), std::forward<KeyFn>(key_of), resolved_chunks);
    if (result.data() != data.data()) {
        if (resolved_chunks <= 1) {
            std::copy_n(result.data(), n, data.data());
        } else {
            detail::run_radix_chunks(resolved_chunks, [&](size_t c) {
                const size_t begin = (n * c) / resolved_chunks;
                const size_t end = (n * (c + 1)) / resolved_chunks;
                std::copy_n(result.data() + begin, end - begin, data.data() + begin);
            });
        }
    }
}

} // namespace splat_transform::utility
