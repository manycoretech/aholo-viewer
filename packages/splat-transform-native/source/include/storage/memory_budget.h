#pragma once
#include <atomic>
#include <cstdint>
#include <functional>
#include <limits>
#include <string_view>

namespace splat_transform::storage {

struct SystemMemoryInfo {
    uint64_t total_physical_bytes = 0;
    uint64_t available_physical_bytes = 0;
};

SystemMemoryInfo query_system_memory() noexcept;

// Parses specs like "16G", "16GiB", "16GB", "8192M", "536870912", "50%", or "0".
// Hybrid percentage & unlimited rule:
// - Empty spec defaults to default_available_ratio (80%) of mem.available_physical_bytes.
// - Explicit 0 with no suffix or any byte/size suffix (e.g. "0", "0B", "0GB", "0.0")
//   returns 0 (Unlimited / Pure In-Memory Mode).
// - Explicit percentage specs (e.g. "50%") scale mem.total_physical_bytes (falling back to
//   mem.available_physical_bytes only if mem.total_physical_bytes == 0).
// Throws std::invalid_argument on "0%", negative values, or malformed specs.
uint64_t parse_memory_limit_spec(
    std::string_view spec,
    const SystemMemoryInfo& mem = query_system_memory(),
    double default_available_ratio = 0.80
);

class MemoryBudget;

class ScopedReservation {
public:
    ScopedReservation() noexcept = default;
    ScopedReservation(MemoryBudget* budget, uint64_t bytes) noexcept;
    ScopedReservation(const ScopedReservation&) = delete;
    ScopedReservation& operator=(const ScopedReservation&) = delete;
    ScopedReservation(ScopedReservation&& other) noexcept;
    ScopedReservation& operator=(ScopedReservation&& other) noexcept;
    ~ScopedReservation() noexcept;

    void release() noexcept;
    void shrink_to(uint64_t new_bytes) noexcept;
    uint64_t bytes() const noexcept { return this->bytes_; }
    explicit operator bool() const noexcept { return this->budget_ != nullptr && this->bytes_ > 0; }

private:
    MemoryBudget* budget_ = nullptr;
    uint64_t bytes_ = 0;
};

class MemoryBudget {
public:
    using EvictCallback = std::function<uint64_t(uint64_t bytes_needed)>;

    explicit MemoryBudget(uint64_t limit_bytes, EvictCallback evict_callback = {});

    uint64_t limit_bytes() const noexcept { return this->limit_bytes_; }
    bool is_unlimited() const noexcept { return this->limit_bytes_ == 0; }

    uint64_t cache_bytes() const noexcept { return this->cache_bytes_.load(std::memory_order_relaxed); }
    uint64_t reserved_bytes() const noexcept { return this->reserved_bytes_.load(std::memory_order_relaxed); }
    uint64_t used_bytes() const noexcept { return this->cache_bytes() + this->reserved_bytes(); }
    uint64_t headroom_bytes() const noexcept {
        const uint64_t limit = this->limit_bytes();
        if (limit == 0) {
            return std::numeric_limits<uint64_t>::max();
        }
        const uint64_t used = this->used_bytes();
        return limit > used ? (limit - used) : 0;
    }

    // Proactively evicts L1 cache pages if needed, then records compute reservation.
    ScopedReservation reserve_compute(uint64_t bytes);

    // Internal cache frame accounting hooks used by TieredCache.
    void acquire_cache_bytes(uint64_t bytes) noexcept;
    void release_cache_bytes(uint64_t bytes) noexcept;
    void release_compute_bytes(uint64_t bytes) noexcept;

    // Computes safe worker count in [1, max_workers] so per_worker_bytes fits comfortably within budget.
    uint32_t recommended_concurrency(uint64_t per_worker_bytes, uint32_t max_workers) const noexcept;

private:
    const uint64_t limit_bytes_ = 0;
    const EvictCallback evict_callback_;
    std::atomic<uint64_t> cache_bytes_ { 0 };
    std::atomic<uint64_t> reserved_bytes_ { 0 };
};

} // namespace splat_transform::storage
