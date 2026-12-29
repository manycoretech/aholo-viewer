#pragma once
#include <storage/memory_budget.h>
#include <storage/schema.h>
#include <storage/scratch_store.h>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <optional>

namespace splat_transform::storage {

struct TieredCacheConfig {
    // std::nullopt => default 80% of query_system_memory().available_physical_bytes
    // 0 => Unlimited / Pure In-Memory Mode (zero disk eviction, zero temp files)
    // > 0 => budgeted two-level RAM + Disk cache
    std::optional<uint64_t> memory_limit_bytes = std::nullopt;
    std::filesystem::path cache_dir; // empty => OS temp directory
};

struct CacheState;
struct PageControlBlock;
class TieredTable;
template<bool Writable>
class PartitionLease;

struct TieredCacheStats {
    uint64_t memory_limit_bytes = 0;
    uint64_t l1_resident_bytes = 0;
    uint64_t l2_allocated_disk_bytes = 0;
    uint64_t l2_bytes_written = 0;
    uint64_t l2_bytes_read = 0;
    uint64_t page_fault_reads = 0;
    uint64_t page_evictions = 0;
};

class ScopedPrepinClaim {
public:
    ScopedPrepinClaim() noexcept = default;
    ScopedPrepinClaim(const ScopedPrepinClaim&) = delete;
    ScopedPrepinClaim& operator=(const ScopedPrepinClaim&) = delete;
    ScopedPrepinClaim(ScopedPrepinClaim&& other) noexcept;
    ScopedPrepinClaim& operator=(ScopedPrepinClaim&& other) noexcept;
    ~ScopedPrepinClaim() noexcept;

    void release() noexcept;
    uint64_t bytes() const noexcept { return this->bytes_; }
    explicit operator bool() const noexcept { return this->claimed_; }

private:
    friend class TieredCache;
    ScopedPrepinClaim(std::shared_ptr<CacheState> state, uint64_t bytes, bool claimed) noexcept;

    std::shared_ptr<CacheState> state_;
    uint64_t bytes_ = 0;
    bool claimed_ = false;
};

class TieredCache {
public:
    explicit TieredCache(TieredCacheConfig config = {});
    ~TieredCache() noexcept;

    TieredCache(const TieredCache&) = delete;
    TieredCache& operator=(const TieredCache&) = delete;

    // Process-wide active cache (set via ScopedCacheScope in pipeline::run, or lazy 80%-RAM default).
    static std::shared_ptr<TieredCache> current();

    MemoryBudget& budget() noexcept;
    const MemoryBudget& budget() const noexcept;
    ScratchStore& scratch() noexcept;
    TieredCacheStats stats() const noexcept;

    // Atomically claims L1 prepin budget (up to 75% of memory_limit_bytes) while preserving
    // extra_working_bytes headroom above live compute reservations.
    ScopedPrepinClaim try_claim_prepin(uint64_t pin_bytes, uint64_t extra_working_bytes = 64ULL << 20) noexcept;

    // Evicts up to target_free_bytes of unpinned L1 frames across priority tiers (Archive -> Cold -> Warm -> Hot).
    uint64_t evict_bytes(uint64_t target_bytes_to_free);
    void evict_if_over_budget();
    static void evict_current_if_over_budget();

private:
    friend class TieredTable;
    template<bool Writable>
    friend class PartitionLease;

    // Internal page lifecycle APIs used by TieredTable and PartitionLease.
    std::shared_ptr<const std::byte[]> build_prototype_frame(const PartitionPlan& plan, uint32_t capacity_rows = 0);
    std::shared_ptr<PageControlBlock> create_page(
        size_t page_byte_size,
        uint32_t capacity_rows,
        ResidencyTier tier,
        std::shared_ptr<const std::byte[]> prototype_frame
    );
    static uint32_t page_capacity_rows(const PageControlBlock& page) noexcept;
    static size_t page_byte_size(const PageControlBlock& page) noexcept;
    static bool page_is_prototype(const PageControlBlock& page) noexcept;
    static const std::byte* page_prototype_data(const PageControlBlock& page) noexcept;
    static std::shared_ptr<const std::byte[]> page_prototype_frame(const PageControlBlock& page) noexcept;
    static void page_add_table_ref(PageControlBlock& page) noexcept;
    static void page_release_table_ref(PageControlBlock& page) noexcept;
    static uint32_t page_table_ref_count(const PageControlBlock& page) noexcept;
    const std::byte* pin_read(PageControlBlock& page, ResidencyTier effective_tier, PinHint hint);
    std::byte* pin_write(PageControlBlock& page, ResidencyTier effective_tier, bool overwrite_all, PinHint hint);
    void unpin(PageControlBlock& page, bool mark_dirty, PinHint hint) noexcept;
    std::shared_ptr<PageControlBlock> clone_page_cow_target(
        PageControlBlock& source,
        ResidencyTier effective_tier
    );
    void update_page_tier(PageControlBlock& page, ResidencyTier new_tier) noexcept;

    std::shared_ptr<CacheState> state_;
};

// RAII process-wide active TieredCache scope (visible to main thread AND all ThreadPool workers).
class ScopedCacheScope {
public:
    explicit ScopedCacheScope(std::shared_ptr<TieredCache> cache);
    explicit ScopedCacheScope(TieredCacheConfig config);
    ~ScopedCacheScope() noexcept;

    ScopedCacheScope(const ScopedCacheScope&) = delete;
    ScopedCacheScope& operator=(const ScopedCacheScope&) = delete;

    const std::shared_ptr<TieredCache>& cache() const noexcept { return this->cache_; }

private:
    std::shared_ptr<TieredCache> cache_;
};

} // namespace splat_transform::storage
